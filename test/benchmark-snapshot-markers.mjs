// SPDX-License-Identifier: MIT
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {readFileSync} from 'node:fs';
import {createSnapshotCompiler} from '../runtime/snapshot-compiler.mjs';

const wasmPath=process.argv[2];
if (!wasmPath) {
  console.error('usage: node test/benchmark-snapshot-markers.mjs /path/to/compiler.wasm');
  process.exitCode=2;
} else {
  const module=new WebAssembly.Module(readFileSync(wasmPath));
  const instructionCounts=[1,8,32,64];
  const warmupPairs=4;
  const measuredPairs=128;
  const totalRequests=instructionCounts.length*2*(warmupPairs+measuredPairs);
  assert(totalRequests<=1200);
  const reports=[];
  let allModuleHashesSame=true;

  for (const instructionCount of instructionCounts) {
    const guestBytes=new Uint8Array(instructionCount).fill(0x90);
    const compileOptions=instructionCount===64?{multiblock:true}:undefined;
    const defaultCompiler=createSnapshotCompiler(module,{
      dispatch:true,memoryProvider:'external',externalProfile:'general'
    });
    const countOnlyCompiler=createSnapshotCompiler(module,{
      dispatch:true,memoryProvider:'external',externalProfile:'general',collectMarkers:false
    });
    const defaultHash=createHash('sha256');
    const countOnlyHash=createHash('sha256');
    let defaultDecoded=0,countOnlyDecoded=0;
    let defaultCallbacks=0,countOnlyCallbacks=0;
    let defaultNs=0,countOnlyNs=0,pairMismatches=0;
    const protocols=new Set();

    try {
      for (let pair=0;pair<warmupPairs;pair++) {
        const pc=0x100000n+BigInt(pair*0x1000);
        const order=(pair&1)===0
          ? [[defaultCompiler,false],[countOnlyCompiler,true]]
          : [[countOnlyCompiler,true],[defaultCompiler,false]];
        for (const [compiler] of order)
          compiler.compile(pc,guestBytes,instructionCount,16,compileOptions);
      }

      for (let pair=0;pair<measuredPairs;pair++) {
        const pc=0x400000n+BigInt(pair*0x1000);
        const pairResults={};
        const order=(pair&1)===0
          ? [[defaultCompiler,'default'],[countOnlyCompiler,'countOnly']]
          : [[countOnlyCompiler,'countOnly'],[defaultCompiler,'default']];
        for (const [compiler,kind] of order) {
          const started=process.hrtime.bigint();
          const result=compiler.compile(pc,guestBytes,instructionCount,16,compileOptions);
          const elapsed=Number(process.hrtime.bigint()-started);
          assert((result.block instanceof Uint8Array) && result.telemetry);
          pairResults[kind]=result.block;
          if (kind==='default') {
            defaultNs+=elapsed;
            defaultDecoded+=result.telemetry.decoded;
            defaultCallbacks+=Array.isArray(result.telemetry.markers)?result.telemetry.markers.length:0;
            defaultHash.update(result.block);
          } else {
            countOnlyNs+=elapsed;
            countOnlyDecoded+=result.telemetry.decoded;
            countOnlyCallbacks+=Number.isInteger(result.telemetry.markerCallbacks)
              ? result.telemetry.markerCallbacks
              : (Number.isInteger(result.telemetry.markerCount)?result.telemetry.markerCount:0);
            if (result.telemetry.markerProtocol) protocols.add(result.telemetry.markerProtocol);
            countOnlyHash.update(result.block);
          }
        }
        if (Buffer.compare(pairResults.default, pairResults.countOnly) !== 0) pairMismatches++;
      }
    } finally {
      defaultCompiler.close();
      countOnlyCompiler.close();
    }

    const defaultDigest=defaultHash.digest('hex');
    const countOnlyDigest=countOnlyHash.digest('hex');
    const modulesSame=pairMismatches===0 && defaultDigest===countOnlyDigest;
    allModuleHashesSame&&=modulesSame;
    reports.push({
      instructions:instructionCount,
      warmupPairs,
      measuredPairs,
      defaultDecoded,
      countOnlyDecoded,
      defaultMarkerCallbacks:defaultCallbacks,
      countOnlyMarkerCallbacks:countOnlyCallbacks,
      countOnlyMarkerProtocols:[...protocols],
      defaultSha256:defaultDigest,
      countOnlySha256:countOnlyDigest,
      pairMismatches,
      moduleHashesSame:modulesSame,
      defaultUsPerRequest:Number((defaultNs/measuredPairs/1000).toFixed(3)),
      countOnlyUsPerRequest:Number((countOnlyNs/measuredPairs/1000).toFixed(3)),
      countOnlyToDefaultElapsedRatio:Number((countOnlyNs/defaultNs).toFixed(4))
    });
  }

  console.log(JSON.stringify({totalRequests,allModuleHashesSame,reports}));
  if (!allModuleHashesSame) process.exitCode=1;
}
