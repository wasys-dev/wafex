// Focused REP fault-state check: compile elf-rep-fault with WasmIRProbe,
// execute the first block, and verify the fault record, RIP retention and
// the pending REP element state (RCX/RSI/RDI) in the frame.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import os from 'node:os';
import { spawnSync } from 'node:child_process';
import { createGuestMemoryImports } from './guest-memory-reference.mjs';

const [probePath, elfPath] = process.argv.slice(2);
const temporary = fs.mkdtempSync(path.join(os.tmpdir(), 'rep-fault-'));
try {
  const prefix = path.join(temporary, 'block');
  const result = spawnSync(probePath, ['--elf', elfPath, prefix], { encoding: 'utf8' });
  assert.equal(result.status, 0, `probe compile failed: ${result.stderr}`);
  const manifest = JSON.parse(fs.readFileSync(`${prefix}.json`, 'utf8'));
  const memory = new WebAssembly.Memory({
    initial: BigInt(manifest.memory_pages), maximum: BigInt(manifest.memory_pages),
    address: 'i64', shared: true,
  });
  const bytes = new Uint8Array(memory.buffer);
  const view = new DataView(memory.buffer);
  const input = fs.readFileSync(elfPath);
  for (const segment of manifest.elf_input.segments) {
    const address = Number(BigInt(segment.address));
    const offset = Number(BigInt(segment.file_offset));
    const size = Number(BigInt(segment.file_size));
    bytes.set(input.subarray(offset, offset + size), address);
  }
  const frameBase = 4096;
  const frame = manifest.frame;
  const register = index => view.getBigUint64(frameBase + frame.gregs_offset + index * 8, true);
  const setRegister = (index, value) => view.setBigUint64(frameBase + frame.gregs_offset + index * 8, value, true);
  const setRip = value => view.setBigUint64(frameBase + frame.rip_offset, value, true);
  const getRip = () => view.getBigUint64(frameBase + frame.rip_offset, true);
  view.setBigUint64(frameBase + frame.gregs_offset + frame.rsp_index * 8, 0x7000000n, true);
  setRip(BigInt(manifest.guest_entry));

  const imports = { memory };
  Object.assign(imports, createGuestMemoryImports({
    memory, frameBase,
    synchronousFaultOffset: frame.synchronous_fault_offset,
    memoryFaultAddressOffset: frame.memory_fault_address_offset,
  }));
  imports.WafexInvalidateCode = () => 0n;
  imports.WafexValidateCodeBytes = () => 0n;
  const mod = await WebAssembly.compile(fs.readFileSync(`${prefix}.wasm`));
  const inst = await WebAssembly.instantiate(mod, { env: imports });
  view.setUint32(frameBase + frame.cooperative_dispatch_budget_offset, 0x7fffffff, true);
  const reason = inst.exports.run(BigInt(frameBase));
  console.log(`exitReason=${reason}`);
  assert.equal(reason, 6n, 'the guest must exit with a synchronous fault');
  const record = view.getBigUint64(frameBase + frame.synchronous_fault_offset, true);
  console.log(`faultRecord=0x${record.toString(16)} (sig=${(record >> 8n) & 0xffn} trap=${(record >> 16n) & 0xffn} code=${(record >> 24n) & 0xffn} err=${(record >> 32n) & 0xffffffffn})`);
  assert.equal((record >> 8n) & 0xffn, 11n, 'SIGSEGV');
  assert.equal((record >> 16n) & 0xffn, 14n, '#PF');
  assert.equal((record >> 32n) & 0xffffffffn, 6n, 'user write to a not-present page');
  const faultAddress = view.getBigUint64(frameBase + frame.memory_fault_address_offset, true);
  console.log(`faultAddress=0x${faultAddress.toString(16)}`);
  assert.equal(faultAddress, 0x10000000n, 'CR2 must be the pending REP STOSB element');
  console.log(`rip=0x${getRip().toString(16)} rcx=${register(1)} rdi=0x${register(7).toString(16)}`);
  assert.equal(getRip(), 0x400016n, 'RIP must be retained at the REP instruction');
  assert.equal(register(1), 64n, 'RCX must keep the full remaining count (pending element not consumed)');
  assert.equal(register(7), 0x10000000n, 'RDI must point at the exact pending element');
  assert.equal(register(0), 0x55n, 'RAX value must be preserved');
  console.log('REP-FAULT-STATE: PASS (record, CR2, RIP, RCX, RDI, RAX all exact)');
} finally {
  fs.rmSync(temporary, { recursive: true, force: true });
}
