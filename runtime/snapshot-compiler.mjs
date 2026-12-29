// SPDX-License-Identifier: MIT
// A single compiler instance serves bounded requests. Private SDK heap only.
function assert(cond, msg) {
  if (!cond) throw new Error(msg || 'Assertion failed');
}
assert.equal = (actual, expected, msg) => {
  if (!Object.is(actual, expected)) throw new Error(msg || `Expected ${String(actual)} === ${String(expected)}`);
};
function randomFillSync(target) {
  // Web Crypto disallows views over the compiler's SharedArrayBuffer.
  const scratch = new Uint8Array(Math.min(65536, target.byteLength));
  for (let off = 0; off < target.byteLength; off += 65536) {
    const chunk = scratch.subarray(0, target.byteLength - off);
    globalThis.crypto.getRandomValues(chunk);
    target.set(chunk, off);
  }
}
import {adaptRegisterBlock, adaptMemoryBlock} from './snapshot-block.mjs';
import {createLinkedBlockReuse} from './linked-block-reuse.mjs';

// Reject unknown operations before installation. Memory profiles admit
// one memory op per instruction or an isolated, ordered pair (RMW,
// memory-indirect CALL or MOVS).
const memoryIR = new Set(['LoadMem','LoadMemTSO','WasmLoadMem','WasmLoadMemTSO','StoreMem','StoreMemTSO',
  'AtomicFetchAdd','AtomicFetchSub','AtomicFetchAnd','AtomicFetchClr','AtomicFetchOr',
  'AtomicFetchXor','AtomicFetchNeg','AtomicSwap','CAS','CASPair','Push','Pop','MemSet','MemCpy',
  'WasmVLoadVectorElement']);
const scalarIR = new Set(['AndWithFlags','TestNZ','Sbfe','Sub','SubNZCV','NZCVSelect','RmifNZCV',
  'Bfi','Ashr','Lshr','Lshl','Orlshl','AddShift','Or','Mul','MulH','CondSubNZCV','LoadDF',
  'Andn','LoadNZCV','StoreNZCV','WasmMaskALU']);
const x87IR = new Set([
  'WasmX87Wait','WasmX87LoadNarrow','WasmX87BinaryStack','WasmCheckX87PendingInvalid',
  'F80Add','F80Sub','F80Mul','F80Div','F80CVT','F80CVTTo','F80CVTToInt','F80CVTInt','F80Cmp',
  'FormContextAddress','LoadContextIndexed','StoreContextIndexed','VExtractToGPR',
]);
const rmwIR = new Set(['BeginBlock','EndBlock','GuestOpcode','Constant','InlineConstant',
  'EntrypointOffset','InlineEntrypointOffset','ExitFunction','WasmLoadMemTSO','StoreMemTSO',
  'Xor','Or','InvalidateFlags','Add','Bfe','AddWithFlags','SubWithFlags','NZCVSelect','RmifNZCV','CarryInvert','StoreAF','StorePF']);
const registerIR = new Set([
  'BeginBlock', 'EndBlock', 'GuestOpcode', 'Constant', 'InlineConstant',
  'EntrypointOffset', 'InlineEntrypointOffset', 'StoreContext', 'StoreRegister',
  'LoadRegister', 'LoadContext', 'SubWithFlags', 'AddWithFlags', 'Add', 'StoreAF', 'StorePF',
  'CondJump', 'ExitFunction', 'WasmSyscall', 'Not', 'Bfe', 'Xor', 'CarryInvert'
]);

export function compileSnapshot(module, pc, input, count, pages, {dispatch=false}={}) {
  const compiler = createSnapshotCompiler(module, {dispatch});
  try {
    return compiler.compile(pc, input, count, pages);
  } finally {
    compiler.close();
  }
}

export function createSnapshotCompiler(module, options) {
  return prepareCompiler(module, false, options);
}

export async function createSnapshotCompilerAsync(module, options) {
  return prepareCompiler(module, true, options);
}

function prepareCompiler(module, asynchronous, {dispatch=false,externalMM=false,
    memoryProvider=externalMM?'external':'none',sharedMemory=false,
    profile,externalProfile=profile??'strict',warmup=false,mem32Table32=false,
    hoistFastMem=false,elideStraightlineBudgetCheck=false,multiblock=false,inlineTlb=false,compat32=false,branchPage=false,
    collectOperations,validateBlock,onReady,compilerMem32=false,collectMarkers=true,linkedBlockReuse=false}={}) {
  assert(['external','software','none'].includes(memoryProvider));
  assert(['strict','general'].includes(externalProfile));
  assert(typeof mem32Table32 === 'boolean');
  assert(typeof hoistFastMem === 'boolean');
  assert(typeof elideStraightlineBudgetCheck === 'boolean');
  assert(typeof multiblock === 'boolean');
  assert(typeof inlineTlb === 'boolean');
  assert(typeof compat32 === 'boolean');
  assert(typeof branchPage === 'boolean');
  assert(!(elideStraightlineBudgetCheck && multiblock),
    'elideStraightlineBudgetCheck (0x0800) and multiblock (0x1000) cannot be combined');
  const hasMemory=memoryProvider!=='none';
  const generalExternal=externalProfile==='general';
  const trackOperations=collectOperations ?? !generalExternal;
  assert(typeof collectMarkers === 'boolean');
  assert(collectMarkers || (generalExternal && !trackOperations),
    'collectMarkers:false requires untracked external-general mode');
  const captureMarkers=collectMarkers;
  const checkBlockValid=validateBlock ?? !generalExternal;
  assert(typeof trackOperations === 'boolean');
  assert(typeof checkBlockValid === 'boolean');
  assert(typeof linkedBlockReuse === 'boolean');
  // No installed handles or authority survive a change of address space.
  let linkedReuse = linkedBlockReuse ? createLinkedBlockReuse() : null, linkedReuseFinal = null;
  let linkedDecodedBytes, branchPageStaged = false;
  assert(!generalExternal || memoryProvider==='external', 'general externalProfile requires external memoryProvider');
  assert(!hasMemory || dispatch);
  let markers, markerCountTotal=0, markerCallbacks=0, markerBatchExpected=false, markerBatchReceived=false,
    accessPositions, rmw, previousAccess;
  let pc, input, count, pages, wantTailChain=false, wantMem32=mem32Table32, wantHoistFastMem=hoistFastMem,
    wantElideBudget=elideStraightlineBudgetCheck, wantMultiblock=multiblock, wantInlineTlb=inlineTlb, wantCompat32=compat32, wantBranchPage=branchPage, wantRelocatablePC=false, busy=false, closed=false, requests=0;
  const operations = new Set();
  assert(typeof compilerMem32 === 'boolean');
  const memory = compilerMem32
    ? new WebAssembly.Memory({shared:true, initial:512, maximum:4096})
    : new WebAssembly.Memory({address:'i64', shared:true, initial:512n, maximum:262144n});
  const _cptr = (n) => compilerMem32 ? Number(n) : BigInt(n);
  const view = () => new DataView(memory.buffer);
  const bytes = (p,n) => new Uint8Array(memory.buffer,Number(p),Number(n));
  const put = (p,v) => view().setBigUint64(p,BigInt(v),true);
  let thread = 0n, result, received = false, coldDecline, compilerExports;
  const mappings = new Map();
  const decoder = new TextDecoder();
  function diagnostic(data) {
    if (typeof process !== 'undefined' && process.stderr?.write) {
      process.stderr.write(data.slice());
    } else {
      console.error(decoder.decode(data.slice()));
    }
  }
  // The compiler's libc break and FEX's anonymous mappings share one
  // linear memory. Claim each mapping in libc before FEX writes to it.
  function reserveCompilerMap(length) {
    // Instantiation can invoke imports before start() receives the exports.
    // Do not publish a mapping until its allocator contract is known.
    if (!compilerExports) return null;
    const page=65536, start=memory.buffer.byteLength;
    const pages=Math.ceil(length/page), end=start+pages*page;
    if (!Number.isSafeInteger(end) || (compilerMem32 && end>0x100000000)) return null;
    const update=compilerExports.__wasm_brk_update;
    if (typeof update==='function') {
      // A wasm32 break at exactly 4 GiB cannot be represented.
      if (compilerMem32 && end===0x100000000) return null;
      const result=update(_cptr(end));
      if ((compilerMem32 ? result>>>0 : result)!==_cptr(end) || memory.buffer.byteLength<end)
        return null;
      return _cptr(start);
    }
    // Legacy stripped compilers can grow memory, but experimental frontend
    // storage requires the break callback to keep live mappings isolated.
    if (typeof compilerExports.WafexFrontendReuseControl==='function') return null;
    try {
      return _cptr(Number(memory.grow(_cptr(pages)))*page);
    } catch (error) {
      if (error instanceof RangeError) return null;
      throw error;
    }
  }
  function syscall(number,...args) {
    const [a,b,c,d,fd] = args.map(Number);
    switch (Number(number)) {
      case 113: {
        assert.equal(a,1); // CLOCK_MONOTONIC
        const ns=globalThis.process?.hrtime?.bigint?.() ?? BigInt(Math.floor(performance.now()*1e6));
        put(b,ns/1000000000n);
        put(b+8,ns%1000000000n);
        return 0n;
      }
      case 66: {
        assert(a===1 || a===2);
        let total=0;
        for(let i=0;i<c;i++){
          const p=view().getBigUint64(b+16*i,true);
          const n=view().getBigUint64(b+16*i+8,true);
          diagnostic(bytes(p,n));
          total+=Number(n);
        }
        return BigInt(total);
      }
      case 245: { // wasm_get_args: one argv entry, empty environment, auxv.
        assert(b >= 256);
        const text = new TextEncoder().encode('wafex-compiler\0');
        view().setUint32(a,256,true);
        view().setUint32(a+8,1,true);
        put(a+16,a+32); put(a+24,a+48); put(a+32,a+224);
        [6,65536,25,a+192,0,0].forEach((v,i) => put(a+56+8*i,v));
        randomFillSync(bytes(a+192,16));
        bytes(a+224,text.length).set(text);
        return 0n;
      }
      case 244: thread=args[0]; return 0n;
      case 278: randomFillSync(bytes(a,b)); return BigInt(b);
      case 172: case 96: case 178: return 1n;
      case 222: { // Fresh anonymous mappings only. Release entire heap at exit.
        assert(!a && b>0 && c===3 && d===34 && fd===-1);
        const p=reserveCompilerMap(b);
        if (p===null) return _cptr(-12); // ENOMEM; no mapping is published
        mappings.set(p,b);
        return p;
      }
      case 215: {
        assert.equal(mappings.get(args[0]),b);
        mappings.delete(args[0]); // no reuse before instance disposal
        return 0n;
      }
      case 64: {
        assert(a===1 || a===2);
        diagnostic(bytes(b,c));
        return BigInt(c);
      }
      // Optional compiler probes (access, affinity, prctl, mprotect, madvise).
      case 48: case 123: case 167: case 226: case 233: return -38n;
      default: throw Error('unexpected compiler syscall '+number);
    }
  }
  const imports = {env:{memory},linux:{syscall,get_thread_area:()=>thread},
    linux_user_poll:{poll_needed:()=>0},pilot:{
      marker(offset,isolated) {
        markerCallbacks++;
        if (markerBatchExpected) {
          assert(!markerBatchReceived && Number.isInteger(offset) && offset>0 && offset<=256 &&
            (isolated===0 || isolated===1), 'invalid aggregate marker callback');
          markerCountTotal+=offset;
          if (isolated) rmw=true;
          markerBatchReceived=true;
          return;
        }
        if (isolated) rmw=true;
        markerCountTotal++;
        if (captureMarkers) markers.push(offset);
      },
      operation(ptr,len) {
        if (!trackOperations) return;
        const name = decoder.decode(bytes(ptr,len).slice());
        if (hasMemory && memoryIR.has(name)) {
          const position=markers.length-1;
          if (!generalExternal) {
            if (rmw) {
              assert.equal(position,0);
              assert.equal(name,['WasmLoadMemTSO','StoreMemTSO'][accessPositions.length]);
            } else if (accessPositions.at(-1)===position) {
              assert(position===0 && accessPositions.length===1 &&
                ((previousAccess==='WasmLoadMemTSO' && name==='Push') ||
                 (previousAccess==='WasmLoadMem' && name==='StoreMem') ||
                 (previousAccess==='WasmLoadMem' && name==='WasmVLoadVectorElement') ||
                 (previousAccess==='StoreMem' && name==='StoreMem')), 'unsupported access pair');
            } else {
              assert(position>=0,'missing instruction marker');
            }
          }
          previousAccess=name;
          accessPositions.push(position);
        }
        operations.add(name);
      },
      request(ptr) {
        assert(!received);
        received = true;
        const a = Number(ptr);
        put(a,pc);
        const mode = (hasMemory?2:+dispatch) | (wantTailChain?0x100:0) | (wantMem32?0x200:0) |
          (wantHoistFastMem?0x400:0) | (wantElideBudget?0x800:0) | (wantMultiblock?0x1000:0) | (wantInlineTlb?0x2000:0) | (wantCompat32?0x4000:0) |
          (!trackOperations?0x8000:0) | (wantBranchPage?0x01000000:0) | (wantRelocatablePC?0x02000000:0);
        [count,pages,input.length,mode].forEach((v,i)=>view().setUint32(a+8+4*i,v,true));
        bytes(a+24,input.length).set(input);
      },
      result(ptr,len,decoded,blocks,ops,reads) {
        assert(received && !result);
        const block = !asynchronous && typeof Buffer !== 'undefined'
          ? Buffer.from(bytes(ptr,len)) : bytes(ptr,len).slice();
        result = {block,telemetry:{decoded,blocks,ops,reads,postRA:true}};
      },
      decline(reasonPtr,reasonLen,opPtr,opLen) {
        assert(coldDecline === undefined, 'cold decline may be reported only once');
        function readIdentifier(ptr,len,required) {
          const n=Number(len);
          if (!Number.isSafeInteger(n) || n<0 || n>47) return required?'other':'';
          const raw=bytes(Number(ptr),n);
          let value='';
          for (const c of raw) {
            if (!((c>=0x30 && c<=0x39) || (c>=0x41 && c<=0x5a) ||
                  (c>=0x61 && c<=0x7a) || c===0x5f)) return required?'other':'';
            value+=String.fromCharCode(c);
          }
          return value || (required?'unknown':'');
        }
        coldDecline={rejectReason:readIdentifier(reasonPtr,reasonLen,true),
          rejectOpName:readIdentifier(opPtr,opLen,false)};
      }
    }};
  for (const {module:ns,name,kind} of WebAssembly.Module.imports(module)) {
    if (kind==='function') (imports[ns]??={})[name]??=()=>{throw Error('unexpected import '+ns+'.'+name)};
  }
  if (asynchronous) return WebAssembly.instantiate(module,imports).then(start);
  return start(new WebAssembly.Instance(module,imports));

  function start({exports:e}) {
    compilerExports=e;
    // Match musl's wasm crt_arch startup but leave main/exit to the one-shot
    // executable. The reactor remains alive until close().
    const args=view().getBigUint64(Number(e.__wasm_process_args.value),true);
    syscall(245,_cptr(args),_cptr(262144));
    e.__init_libc(view().getBigUint64(Number(args)+24,true),view().getBigUint64(Number(args)+32,true));
    e.__libc_start_init();
    e.__wasm_call_ctors();
    onReady?.(e,memory);
    const markerBatchProtocol=typeof e.WafexCompileSnapshot==='function' &&
      e.WafexCompileSnapshot.length===1;
    const api = {
      compile(address, snapshot, limit, memoryPages, {tailChaining=false, coldTrial=false, coldProbe=false, coldReadOnly=false, mem32Table32: callMem32=mem32Table32,
        hoistFastMem: callHoist=hoistFastMem, elideStraightlineBudgetCheck: callElideBudget=elideStraightlineBudgetCheck,
        multiblock: callMultiblock=multiblock, inlineTlb: callInlineTlb=inlineTlb, compat32: callCompat32=compat32, branchPage: callBranchPage=branchPage, relocatablePC=false, observeLinkedPC=false}={}) {
        assert(!closed && !busy);
        // Staged code can depend on a second executable mapping. Compile it
        // normally and consume the staged bytes in the compiler itself.
        if (linkedReuse && branchPageStaged) relocatablePC=false;
        assert(typeof coldProbe === 'boolean');
        assert(typeof coldReadOnly === 'boolean');
        assert(!coldProbe || coldTrial === true, 'coldProbe requires coldTrial:true');
        assert(!coldReadOnly || coldProbe === true, 'coldReadOnly requires coldProbe:true');
        if (coldTrial) {
          assert(typeof e.WafexTryColdSnapshot==='function' && dispatch &&
            memoryProvider==='external' && generalExternal && captureMarkers &&
            !callCompat32 && !tailChaining && !callMultiblock && !callBranchPage,
            'cold trial requires an experimental compiler and immutable single-page x86-64 fixture');
          assert(!coldProbe || typeof e.WafexProbeColdSnapshot==='function',
            'coldProbe requires an experimental compiler with WafexProbeColdSnapshot');
          assert(!coldReadOnly || typeof e.WafexProbeReadOnlyColdSnapshot==='function',
            'coldReadOnly requires an experimental compiler with WafexProbeReadOnlyColdSnapshot');
        }
        assert(typeof tailChaining === 'boolean');
        assert(typeof callMem32 === 'boolean');
        assert(typeof callHoist === 'boolean');
        assert(typeof callElideBudget === 'boolean');
        assert(typeof callMultiblock === 'boolean');
        assert(typeof callInlineTlb === 'boolean');
        assert(typeof callCompat32 === 'boolean');
        assert(typeof relocatablePC === 'boolean' && typeof observeLinkedPC === 'boolean');
        assert(!relocatablePC || (!coldTrial && !callCompat32 && !callInlineTlb && !callElideBudget &&
          !observeLinkedPC && hasMemory && dispatch && typeof e.WafexGetLinkedPCOffsetV1 === 'function'));
        assert(!observeLinkedPC || (!coldTrial && typeof e.WafexGetLinkedPCObservationV1 === 'function'));
        assert(typeof callBranchPage === 'boolean');
        assert(!callBranchPage || (callMultiblock && hasMemory && typeof e.WafexBranchPageControl === 'function'),
          'branchPage (0x01000000) requires multiblock, external memoryProvider, and v1.9.40+ compiler');
        assert(!callInlineTlb || callHoist, 'inlineTlb (0x2000) requires hoistFastMem (0x0400)');
        assert(!(callElideBudget && callMultiblock),
          'elideStraightlineBudgetCheck (0x0800) and multiblock (0x1000) cannot be combined');
        assert(!callElideBudget || (hasMemory && !callMultiblock),
          'elideStraightlineBudgetCheck (0x0800) requires external memoryProvider');
        assert(!callMultiblock || (dispatch && hasMemory),
          'multiblock (0x1000) requires dispatch and external memoryProvider');
        assert(!tailChaining || (generalExternal && hasMemory),
          'tailChaining requires general externalProfile and external memoryProvider');
        assert(typeof address === 'bigint' && address >= 0n && address < (1n<<47n));
        const remaining=4096-Number(address&4095n);
        assert(snapshot instanceof Uint8Array && snapshot.length &&
          (snapshot.length<=remaining || (dispatch && limit===1 && snapshot.length<=15)));
        assert(Number.isSafeInteger(limit) && limit > 0 && limit <= 256);
        assert(Number.isSafeInteger(memoryPages) && memoryPages > 0 && memoryPages <= 262144);
        pc=address; input=snapshot; count=limit; pages=memoryPages; wantTailChain=tailChaining;
        wantMem32=callMem32; wantHoistFastMem=callHoist; wantElideBudget=callElideBudget; wantMultiblock=callMultiblock; wantInlineTlb=callInlineTlb; wantCompat32=callCompat32; wantBranchPage=callBranchPage; wantRelocatablePC=relocatablePC;
        operations.clear();
        markers=captureMarkers?[]:undefined;
        markerCountTotal=0;
        markerCallbacks=0;
        markerBatchExpected=!captureMarkers && markerBatchProtocol;
        markerBatchReceived=false;
        accessPositions=[];
        previousAccess=undefined;
        rmw=false;
        if (hasMemory) assert(limit <= (wantMultiblock ? 64 : 32));
        received=false;
        coldDecline=undefined;
        busy=true;
        // Authorization is supplied by the caller for this exact snapshot.
        // Marker and operation observations must still execute the compiler.
        const canLink = linkedReuse && relocatablePC === true &&
          dispatch && memoryProvider === 'external' && generalExternal && !captureMarkers &&
          !trackOperations && !checkBlockValid && !coldTrial && !coldProbe && !coldReadOnly &&
          !observeLinkedPC &&
          !callCompat32 && !callInlineTlb && !callElideBudget && !branchPageStaged &&
          snapshot.buffer instanceof ArrayBuffer && snapshot.length <= remaining &&
          typeof e.WafexGetLastDecodedBytes === 'function';
        const linkOptions = canLink ? {memoryPages, mem32Table32:callMem32, tailChaining,
          multiblock:callMultiblock, hoistFastMem:callHoist,
          elideStraightlineBudgetCheck:callElideBudget, inlineTlb:callInlineTlb, branchPage:callBranchPage,
          compat32:callCompat32, coldTrial, coldProbe, coldReadOnly, relocatablePC, observeLinkedPC,
          stagedP2:branchPageStaged} : null;
        let inWasm = false;
        try {
          if (canLink) {
            const hit = linkedReuse.lookup(address, snapshot, limit, linkOptions);
            if (hit) {
              // The helper returns owned bytes and a rebased proof. Restore the
              // side channel and the per-request fields without touching Wasm.
              const {decodedBytes, ...output} = hit;
              linkedDecodedBytes=decodedBytes;
              if (!asynchronous && typeof Buffer !== 'undefined') output.block=Buffer.from(output.block.buffer,output.block.byteOffset,output.block.byteLength);
              output.telemetry={...output.telemetry, compilerLinearBytes:memory.buffer.byteLength, request:++requests,
                reads:0, ops:0, markerCount:output.telemetry.decoded, markerCallbacks:0,
                markerProtocol:'linked-reuse', accesses:0, accessPositions:[], linkedReuse:true};
              return output;
            }
          }
          linkedDecodedBytes=undefined;
          inWasm=true;
          const status=coldTrial ? (coldProbe ? (coldReadOnly ? e.WafexProbeReadOnlyColdSnapshot() : e.WafexProbeColdSnapshot()) : e.WafexTryColdSnapshot()) : markerBatchExpected
            ? e.WafexCompileSnapshot(0x4d430001)
            : e.WafexCompileSnapshot();
          if (!coldTrial && (status===0 || status===4 || status===5)) branchPageStaged=false;
          if (status===0 || status===4 || (coldTrial && status===6) || (coldProbe && status===7)) inWasm = false;
          if (status===0 && markerBatchExpected)
            assert(markerBatchReceived && markerCallbacks===1,
              'compact marker protocol did not return exactly one summary callback');
          if (status===4) {
            assert(dispatch && remaining<15 && input.length===remaining && !result && !operations.size);
            return {needPage:address+BigInt(remaining)};
          }
          if (status===5) {
            assert(wantBranchPage && typeof e.WafexBranchPageControl === 'function' && !result);
            return {needBranchPage:e.WafexBranchPageControl(0,0n,0)};
          }
          if (coldProbe && status===7) {
            assert(!result, 'declined cold probe unexpectedly returned a Wasm module');
            return {coldDeclined:true,
              rejectReason:coldDecline?.rejectReason ?? 'unknown',
              rejectOpName:coldDecline?.rejectOpName ?? ''};
          }
          if (coldTrial && status===6) {
            assert(result && result.telemetry.reads>0 && result.telemetry.ops>0 &&
              markerCountTotal===result.telemetry.decoded && markerCountTotal>0 &&
              markerCountTotal<=count && result.block.toString('ascii',0,4)==='CIR3');
            return {coldIR:result.block,telemetry:{...result.telemetry,markers,
              compilerLinearBytes:memory.buffer.byteLength,request:++requests}};
          }
          assert.equal(status,0);
          assert(result && result.telemetry.reads>0);
          result.telemetry.compilerLinearBytes=memory.buffer.byteLength;
          result.telemetry.request=++requests;
          if (dispatch) {
            // A conditional can add several IR exit blocks for one basic block.
            assert(result.telemetry.decoded > 0 && result.telemetry.decoded <= count && (!trackOperations || operations.size));
            if (trackOperations) {
              result.telemetry.operations=Array.from(operations);
            }
            if (hasMemory) {
              if (!wantBranchPage) assert.equal(markerCountTotal,result.telemetry.decoded);
              if (!generalExternal && (accessPositions[1]===0 || operations.has('MemSet') || operations.has('MemCpy') ||
                  operations.has('Break') || operations.has('Div') || operations.has('UDiv') ||
                  operations.has('WasmCheckAlignment') || operations.has('WasmX87Wait') ||
                  operations.has('WasmCheckX87PendingInvalid')))
                assert.equal(markers.length,1);
              result.telemetry.accesses=accessPositions.length;
              if (captureMarkers) result.telemetry.markers=markers;
              else {
                result.telemetry.markerCount=markerCountTotal;
                result.telemetry.markerCallbacks=markerCallbacks;
                result.telemetry.markerProtocol=markerBatchExpected?'aggregate':'per-marker';
              }
              result.telemetry.accessPositions=accessPositions;
            }
            if (rmw) {
              assert(hasMemory && markerCountTotal===1 && (!trackOperations || accessPositions.length===2));
              if (!generalExternal) {
                assert(operations.has('AddWithFlags') || operations.has('SubWithFlags'));
                for (const name of operations) assert(rmwIR.has(name),'unsupported RMW IR: '+name);
              }
              result.telemetry.rmw=true;
            } else if (!generalExternal) {
              for (const name of operations)
                assert(registerIR.has(name) || (hasMemory && (memoryIR.has(name) || scalarIR.has(name) || x87IR.has(name) ||
                  name==='VCastFromGPR' || name==='VZip' || name==='LoadNamedVectorConstant' ||
                  name==='WasmCheckAlignment' || name==='Break' || name==='Div' || name==='UDiv' ||
                  name==='WasmExtendALU' || name==='Select' || name==='VAdd' ||
                  name==='WasmVExtractToGPR' || name==='And' || name==='InvalidateFlags' ||
                  name==='WasmCheckMXCSR' || name==='SetRoundingMode')), 'unsupported dispatch IR: '+name);
            } else if (checkBlockValid) {
              assert(WebAssembly.validate(result.block),'invalid emitted wasm block');
            }
          } else {
            assert.equal(result.telemetry.decoded,count);
            assert.equal(result.telemetry.blocks,1);
          }
          const block=hasMemory ? adaptMemoryBlock(result.block,pages,sharedMemory,{general:generalExternal,tailChaining:wantTailChain,mem32Table32:wantMem32})
                             : adaptRegisterBlock(result.block,pages);
          const output = {block,telemetry:result.telemetry};
          if (relocatablePC) {
            const exitOffset = e.WafexGetLinkedPCOffsetV1();
            assert(typeof exitOffset === 'bigint' && exitOffset >= -4095n && exitOffset <= 4095n);
            // A null proof means this is an ordinary, nonrelocatable module.
            output.relocatablePC = exitOffset === 0n ? null : Object.freeze({
              entryPC:address, exitOffset, memoryPages, mem32Table32:callMem32,
              options:Object.freeze({tailChaining, multiblock:callMultiblock, hoistFastMem:callHoist,
                elideStraightlineBudgetCheck:callElideBudget, inlineTlb:callInlineTlb, branchPage:callBranchPage}),
            });
          }
          if (observeLinkedPC) {
            const status = e.WafexGetLinkedPCObservationV1();
            const names = ['notChecked','proven','invalidExtent','notSingleBlock','unsupportedIR','unsafeExit'];
            assert(Number.isInteger(status) && status >= 0 && status < names.length);
            // Structural proof only: this does not enable code generation or authorize reuse.
            output.linkedPCObservation = names[status];
          }
          if (canLink && output.relocatablePC) {
            // remember() copies both inputs and output. Capture the native
            // decoded-byte side channel before another compile can replace it.
            linkedReuse.remember(address, snapshot, limit, linkOptions,
              {...output, decodedBytes:e.WafexGetLastDecodedBytes() >>> 0});
          }
          return output;
        } catch (err) {
          if (inWasm || err instanceof WebAssembly.RuntimeError) {
            closed=true; // A trapped or aborted compiler must not be reused.
          }
          throw err;
        } finally {
          busy=false;
          wantTailChain=false;
          wantBranchPage=false;
          wantRelocatablePC=false;
          input=result=undefined;
          markerBatchExpected=false;
          markerBatchReceived=false;
          coldDecline=undefined;
        }
      },
      close() {
        assert(!busy);
        try {
          if (!closed) {
            closed=true;
            e.WafexCloseCompiler();
          }
        } finally {
          if (linkedReuse) {
            linkedReuse.clear();
            linkedReuseFinal={...linkedReuse.stats};
            linkedReuse=null;
          }
        }
      },
      get linkedReuseStats() {
        return linkedReuse ? {...linkedReuse.stats} : linkedReuseFinal;
      },
      getLastDecodedBytes() {
        if (closed || typeof e.WafexGetLastDecodedBytes !== 'function') return 0;
        return linkedDecodedBytes ?? (e.WafexGetLastDecodedBytes() >>> 0);
      },
      stageBranchPage(pageBase, pageBytes) {
        assert(!closed && !busy && typeof e.WafexBranchPageControl === 'function');
        assert(typeof pageBase === 'bigint' && (pageBase & 4095n) === 0n && pageBase < (1n<<47n));
        assert(pageBytes instanceof Uint8Array && pageBytes.length > 0 && pageBytes.length <= 4096);
        const ptr = Number(e.WafexBranchPageControl(1, pageBase, pageBytes.length));
        assert(ptr > 0, 'WafexBranchPageControl(stage) rejected page2');
        branchPageStaged=true;
        bytes(ptr, pageBytes.length).set(pageBytes);
      },
      getUsedBranchPage() {
        if (closed || linkedDecodedBytes !== undefined || typeof e.WafexBranchPageControl !== 'function') return 0n;
        return e.WafexBranchPageControl(2, 0n, 0);
      },
      getBranchPageSpan() {
        if (closed || linkedDecodedBytes !== undefined || typeof e.WafexBranchPageControl !== 'function') return {minOffset:0,length:0};
        const packed = e.WafexBranchPageControl(3, 0n, 0);
        return {minOffset:Number(packed>>32n),length:Number(packed&0xffffffffn)};
      },
      clearBranchPage() {
        if (!closed && typeof e.WafexBranchPageControl === 'function') {
          e.WafexBranchPageControl(4, 0n, 0);
          branchPageStaged=false;
        }
      },
      preRAColdControl(op, arg = 0n) {
        assert(!closed && !busy && typeof e.WafexPreRAColdControl === 'function');
        return e.WafexPreRAColdControl(op >>> 0, BigInt(arg));
      },
      preRAColdStats(metric) {
        assert(!closed && typeof e.WafexPreRAColdStats === 'function');
        return e.WafexPreRAColdStats(metric >>> 0);
      }
    };
    if (warmup) {
      // Opt-in one-time warmup to move lazy decoder/RA init and Liftoff
      // compilation off the first guest block compile.
      api.compile(0x400000n, new Uint8Array([0x90]), 1, 1);
    }
    return api;
  }
}

export function createSnapshotImports(compiler, getMemory, {traceBranches=true}={}) {
  // The memory32 artifact retains i64 pointer parameters in its host ABI.
  const offset = value => typeof value === 'bigint' ? Number(value) : value >>> 0;
  const branchFlag = 0x01000000;
  const options = {
    multiblock: true, hoistFastMem: true, inlineTlb: false,
    tailChaining: true, mem32Table32: true,
  };
  // Reuse is an explicit experimental compiler capability. A second
  // page or a staged retry always goes through the ordinary compiler.
  const linked = !!compiler.linkedReuseStats;
  let requested = 0n;
  function compile(mem, pc, ptr, length, countPtr, output, capacity, limit, branchPage, firstPage=false) {
    const bytes = new Uint8Array(mem.buffer, offset(ptr), offset(length)).slice();
    const result = compiler.compile(pc, bytes, Math.min(64, offset(limit)),
      mem.buffer.byteLength / 65536, {...options, branchPage,
        relocatablePC: linked && firstPage && pc > 0n && bytes.length <= 4096 - Number(pc & 4095n)});
    if (result.needPage !== undefined) return -1;
    if (result.needBranchPage !== undefined) {
      requested = result.needBranchPage;
      return 5;
    }
    if (result.block.length > offset(capacity)) return 0;
    new Uint8Array(mem.buffer, offset(output), result.block.length).set(result.block);
    new DataView(mem.buffer).setUint32(offset(countPtr), result.telemetry.decoded, true);
    return result.block.length;
  }
  return {
    take_consumed_bytes: () => compiler.getLastDecodedBytes(),
    get_requested_branch_page() {
      const page = requested;
      requested = 0n;
      return page;
    },
    compile_snapshot(pc, ptr, length, countPtr, output, capacity, limit) {
      requested = 0n;
      const mem = getMemory();
      if (!mem) return 0;
      return compile(mem, pc, ptr, length, countPtr, output, capacity, limit, traceBranches && limit > 1, true);
    },
    compile_snapshot_2page(pc, ptr, length, pageBase, pagePtr, pageLen, countPtr, output, capacity, limit, flags) {
      requested = 0n;
      const mem = getMemory();
      if (!mem) return 0;
      const stage = (Number(flags) & branchFlag) !== 0;
      if (!stage) {
        // The dispatcher declined page 2. Do not recursively request it again.
        return compile(mem, pc, ptr, length, countPtr, output, capacity, limit, false);
      }
      if (Number(pageLen) !== 4096 || pageBase <= 0n || pageBase >= (1n<<47n) || (pageBase & 4095n)) return 0;
      try {
        // The staging buffer can overlap the output region.
        compiler.stageBranchPage(pageBase, new Uint8Array(mem.buffer, offset(pagePtr), Number(pageLen)).slice());
        return compile(mem, pc, ptr, length, countPtr, output, capacity, limit, true);
      } finally {
        compiler.clearBranchPage();
      }
    },
  };
}
