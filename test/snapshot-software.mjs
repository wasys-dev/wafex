// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';
import {instantiateMemoryBlock} from '../runtime/snapshot-block.mjs';

const module=new WebAssembly.Module(readFileSync(process.argv[2]));
let e,memory;
const compiler=createSnapshotCompiler(module,{dispatch:true,memoryProvider:'software',sharedMemory:true,
  onReady(exports,mem) {e=exports;memory=mem;}});
// mov [rbx],rax / mov rcx,[rbx] with an unaligned 3+5 split.
const bytes=Buffer.from('488903488b0beb00','hex');
const {block,telemetry}=compiler.compile(0x401000n,bytes,2,262144);
assert.equal(telemetry.accesses,2);
const frame=e.PrepareScalarProbe();
assert(frame);
const instantiate=bytes=>instantiateMemoryBlock(new WebAssembly.Module(bytes),memory,e);
const instance=instantiate(block);
assert.equal(instance.exports.run(frame),0n);
assert.equal(e.CheckScalarProbe(),1);
// LOCK XADD [rbx],rax / MOV rcx,[rbx]. Check old and new values separately.
const atomicBytes=Buffer.from('f0480fc103488b0beb00','hex');
const atomic=compiler.compile(0x402000n,atomicBytes,2,262144);
assert.deepEqual(atomic.telemetry.accessPositions,[0,1]);
assert(atomic.telemetry.operations.includes('AtomicFetchAdd'));
e.PrepareAtomicProbe();
const rmw=instantiate(atomic.block);
assert.equal(rmw.exports.run(frame),0n);
assert.equal(e.CheckAtomicProbe(),1);
// PADDD xmm15,xmm15 / MOVDQU [rbx],xmm15 / MOVDQU xmm1,[rbx].
const vectorBytes=Buffer.from('66450ffefff3440f7f3bf30f6f0beb00','hex');
const vector=compiler.compile(0x403000n,vectorBytes,3,262144);
assert.deepEqual(vector.telemetry.accessPositions,[1,2]);
assert(vector.telemetry.operations.includes('VAdd'));
e.PrepareVectorProbe();
const simd=instantiate(vector.block);
assert.equal(simd.exports.run(frame),0n);
assert.equal(e.CheckVectorProbe(),1);
const addBytes=Buffer.from('014308eb00','hex');
const add=compiler.compile(0x404000n,addBytes,32,262144);
assert.equal(add.telemetry.rmw,true);
assert.equal(add.telemetry.decoded,1);
const plain=instantiate(add.block);
for (const phase of [0,1,2]) {
  assert.equal(e.PrepareRmwProbe(phase),1);
  assert.equal(plain.exports.run(frame),phase===2?0n:0x57465801n);
  assert.equal(e.CheckRmwProbe(phase),1,'split RMW phase '+phase);
}
compiler.close();
if (process.argv[3]) {
  const ext=createSnapshotCompiler(new WebAssembly.Module(readFileSync(process.argv[3])),
    {dispatch:true,memoryProvider:'external',sharedMemory:true});
  assert.deepEqual(ext.compile(0x401000n,bytes,2,262144).block,block);
  assert.deepEqual(ext.compile(0x402000n,atomicBytes,2,262144).block,atomic.block);
  assert.deepEqual(ext.compile(0x403000n,vectorBytes,3,262144).block,vector.block);
  assert.deepEqual(ext.compile(0x404000n,addBytes,32,262144).block,add.block);
  ext.close();
}
console.log(JSON.stringify({provider:'software',decoded:telemetry.decoded,atomic:atomic.telemetry.decoded,split:[3,5],ok:true,
  vector:vector.telemetry.decoded,vectorSplit:[3,13],rmwRetry:true,identicalModule:!!process.argv[3]}));
