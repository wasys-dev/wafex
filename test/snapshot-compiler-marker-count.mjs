// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler, createSnapshotCompilerAsync} from '../runtime/snapshot-compiler.mjs';

const args=process.argv.slice(2);
const requireCompact=args.includes('--require-compact');
const wasmPath=args.find(arg=>arg!=='--require-compact');
if (!wasmPath) {
  console.error('usage: node test/snapshot-compiler-marker-count.mjs /path/to/compiler.wasm [--require-compact]');
  process.exitCode=2;
} else {
  const module=new WebAssembly.Module(readFileSync(wasmPath));
  const corpus=[
    ['4889f84801f0c3',32],
    ['488903488b0beb00',2],
    ['f0480fc103488b0beb00',2],
    ['66450ffefff3440f7f3bf30f6f0beb00',3],
    ['014308eb00',32],
    ['488b07c3',32],
    ['488907c3',32],
    ['4883c001c3',32],
  ].map(([hex,count])=>({bytes:Buffer.from(hex,'hex'),count}));
  const plain=createSnapshotCompiler(module,{dispatch:true,memoryProvider:'external',externalProfile:'general'});
  let compileExportArity=-1;
  let compactProtocolAvailable=false;
  const countOnly=createSnapshotCompiler(module,{dispatch:true,memoryProvider:'external',externalProfile:'general',collectMarkers:false,
    onReady(exports) {
      assert.equal(typeof exports.__wasm_brk_update,'function',
        'standalone compiler needs the SDK heap reservation callback after export stripping');
      compileExportArity=exports.WafexCompileSnapshot.length;
      compactProtocolAvailable=compileExportArity===1;
    }});
  const collected=createSnapshotCompiler(module,{dispatch:true,memoryProvider:'external',externalProfile:'general',collectOperations:true});
  const plainHash=createHash('sha256');
  const countOnlyHash=createHash('sha256');
  const collectedHash=createHash('sha256');
  const count=120;
  let decoded=0,reads=0,outputBytes=0,markerCount=0,firstBlock;
  assert(compileExportArity===0 || compileExportArity===1,'unexpected WafexCompileSnapshot arity');
  if (requireCompact) assert(compactProtocolAvailable,'compiler lacks the compact marker mode parameter');

  try {
    for (let i=0;i<count;i++) {
      const item=corpus[i%corpus.length];
      const pc=0x400000n+BigInt(i*0x1000);
      const plainResult=plain.compile(pc,item.bytes,item.count,16);
      const countOnlyResult=countOnly.compile(pc,item.bytes,item.count,16);
      const collectedResult=collected.compile(pc,item.bytes,item.count,16);
      if (i===0) firstBlock=Buffer.from(plainResult.block);
      const plainTelemetry=plainResult.telemetry;
      const countOnlyTelemetry=countOnlyResult.telemetry;
      const collectedTelemetry=collectedResult.telemetry;

      assert((plainResult.block instanceof Uint8Array) && (countOnlyResult.block instanceof Uint8Array) && (collectedResult.block instanceof Uint8Array));
      assert.deepEqual(plainResult.block,countOnlyResult.block);
      assert.deepEqual(plainResult.block,collectedResult.block);
      assert(Array.isArray(plainTelemetry.markers), 'omitting collectMarkers must retain per-marker telemetry');
      assert.equal(Object.hasOwn(countOnlyTelemetry,'markers'),false,
        'explicit count-only mode must omit per-marker telemetry');
      assert.equal(countOnlyTelemetry.markerCount,plainTelemetry.markers.length);
      assert.equal(countOnlyTelemetry.markerProtocol,compactProtocolAvailable?'aggregate':'per-marker');
      assert.equal(countOnlyTelemetry.markerCallbacks,compactProtocolAvailable?1:countOnlyTelemetry.markerCount);
      assert.deepEqual(collectedTelemetry.markers,plainTelemetry.markers,
        'operation tracking must preserve marker order and values');
      if (i===0) assert.deepEqual(plainTelemetry.markers,[0,3,6],
        'default mode must retain the original per-instruction marker offsets');
      for (const key of ['decoded','blocks','ops','reads','postRA','compilerLinearBytes','request'])
        assert.equal(plainTelemetry[key],countOnlyTelemetry[key],`${key} differs with count-only markers`);
      for (const key of ['decoded','blocks','ops','reads','postRA','compilerLinearBytes','request'])
        assert.equal(plainTelemetry[key],collectedTelemetry[key],`${key} differs with operation tracking`);
      assert.equal(plainTelemetry.rmw,countOnlyTelemetry.rmw,'RMW state differs with count-only markers');
      assert.equal(plainTelemetry.rmw,collectedTelemetry.rmw,'RMW state differs with operation tracking');

      plainHash.update(plainResult.block);
      countOnlyHash.update(countOnlyResult.block);
      collectedHash.update(collectedResult.block);
      const coreTelemetry={decoded:plainTelemetry.decoded,blocks:plainTelemetry.blocks,ops:plainTelemetry.ops,
        reads:plainTelemetry.reads,postRA:plainTelemetry.postRA,request:plainTelemetry.request};
      plainHash.update(JSON.stringify(coreTelemetry));
      countOnlyHash.update(JSON.stringify({...coreTelemetry,markerCount:countOnlyTelemetry.markerCount}));
      collectedHash.update(JSON.stringify({...coreTelemetry,markerCount:collectedTelemetry.markers.length}));
      decoded+=plainTelemetry.decoded;
      reads+=plainTelemetry.reads;
      outputBytes+=plainResult.block.length;
      markerCount+=plainTelemetry.markers.length;
    }

    const branchPc=0x63fd10n,targetPc=0x6414b0n,caller=new Uint8Array(16);
    caller[0]=0xe8;
    new DataView(caller.buffer).setInt32(1,Number(targetPc-(branchPc+5n)),true);
    caller[5]=0xc3;
    const branchRequest=countOnly.compile(branchPc,caller,64,16,
      {multiblock:true,tailChaining:true,branchPage:true});
    assert.deepEqual(branchRequest,{needBranchPage:0x641000n});
    const secondPage=new Uint8Array(4096);
    secondPage.set([0x48,0x31,0xc0,0xc3],0x4b0);
    countOnly.stageBranchPage(branchRequest.needBranchPage,secondPage);
    const branchRetry=countOnly.compile(branchPc,caller,64,16,
      {multiblock:true,tailChaining:true,branchPage:true});
    assert((branchRetry.block instanceof Uint8Array));
    assert.equal(branchRetry.telemetry.markerProtocol,compactProtocolAvailable?'aggregate':'per-marker');
    assert.equal(branchRetry.telemetry.markerCallbacks,
      compactProtocolAvailable?1:branchRetry.telemetry.markerCount);
    const afterBranch=countOnly.compile(0x650000n,new Uint8Array([0x90,0xc3]),2,16,
      {multiblock:true,tailChaining:true,branchPage:true});
    assert((afterBranch.block instanceof Uint8Array),'marker mode must remain reusable after branch-page retry');
    const pageEnd=countOnly.compile(0x63ffffn,new Uint8Array([0xe8]),1,16,
      {multiblock:true,tailChaining:true,branchPage:true});
    assert.deepEqual(pageEnd,{needPage:0x640000n},'sequential page status must not be mistaken for a marker summary');
    const afterPage=countOnly.compile(0x651000n,new Uint8Array([0x90,0xc3]),2,16,
      {multiblock:true,tailChaining:true,branchPage:true});
    assert((afterPage.block instanceof Uint8Array),'marker mode must remain reusable after sequential page request');
    assert.equal(afterPage.telemetry.markerCallbacks,compactProtocolAvailable?1:afterPage.telemetry.markerCount);
  } finally {
    plain.close();
    countOnly.close();
    collected.close();
  }

  // Exercise the browser-style asynchronous start path as well as the
  // synchronous instances above. A fresh compile must emit the same block.
  const asyncCompiler=await createSnapshotCompilerAsync(module,{
    dispatch:true,memoryProvider:'external',externalProfile:'general',
    onReady(exports) {
      assert.equal(typeof exports.__wasm_brk_update,'function',
        'async compiler needs the SDK heap reservation callback');
    },
  });
  try {
    const result=asyncCompiler.compile(0x400000n,corpus[0].bytes,corpus[0].count,16);
    assert(result.block instanceof Uint8Array,'async compiler did not emit a block');
    assert.deepEqual(Buffer.from(result.block),firstBlock,'async and sync blocks differ');
  } finally {
    asyncCompiler.close();
  }

  const plainDigest=plainHash.digest('hex');
  const countOnlyDigest=countOnlyHash.digest('hex');
  const collectedDigest=collectedHash.digest('hex');
  assert.equal(countOnlyDigest,collectedDigest,'count-only and tracked modes must emit equivalent blocks and core telemetry');
  console.log(JSON.stringify({
    mode:'external-general',
    compiledBlocks:count,
    compileExportArity,
    compactProtocolAvailable,
    markerArrayRetainedByDefault:true,
    explicitCountOnly:true,
    trackedMarkersPreserved:true,
    markerCount,
    decoded,
    reads,
    outputBytes,
    equivalentCountOnlyAndTrackedOutput:true,
    branchPageRetryProtocol:compactProtocolAvailable?'aggregate':'per-marker',
    defaultDigest:plainDigest,
    countOnlyAndTrackedDigest:countOnlyDigest
  }));
}
