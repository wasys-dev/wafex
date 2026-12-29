// SPDX-License-Identifier: MIT
// Execute upstream FEX NASM tests through the real x86 -> IR -> Wasm path.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import {fileURLToPath} from 'node:url';
import {spawnSync} from 'node:child_process';

const [probeArg, fexArg, outputArg] = process.argv.slice(2);
if (!probeArg || !fexArg || !outputArg) {
  console.error('usage: node test/fex-asm-shifts.mjs <WasmIRProbe> <External/FEX> <output-dir>');
  process.exit(2);
}
const probe = path.resolve(probeArg);
const fex = path.resolve(fexArg);
const output = path.resolve(outputArg);
const runner = path.join(path.dirname(fileURLToPath(import.meta.url)), 'run-elf.mjs');
const revision = 'd53d985827bc07ebd995d61b30ab57377ffb419c';
const cases = [
  'Primary/SHL.asm', 'Primary/SHR.asm', 'Primary/ROL_Flags.asm', 'Primary/ROR_Flags.asm',
  // Carry rotates: byte/word immediate, then word/dword/qword CL and
  // dword masked counts (including a zero count that must preserve CF).
  'PrimaryGroup/2_D0_02.asm', 'PrimaryGroup/2_D0_03.asm',
  'PrimaryGroup/2_D1_02.asm', 'PrimaryGroup/2_D1_03.asm',
  'PrimaryGroup/2_D3_02.asm', 'PrimaryGroup/2_D3_02_2.asm', 'PrimaryGroup/2_D3_02_3.asm',
  'PrimaryGroup/2_D3_02_4.asm', 'PrimaryGroup/2_D3_02_5.asm',
  'PrimaryGroup/2_D3_03.asm', 'PrimaryGroup/2_D3_03_2.asm', 'PrimaryGroup/2_D3_03_3.asm',
  'PrimaryGroup/2_D3_03_7.asm', 'PrimaryGroup/2_D3_03_8.asm',
];
const registers = ['RAX', 'RBX', 'RCX', 'RDX', 'RSI', 'RDI', 'RBP', 'RSP',
  'R8', 'R9', 'R10', 'R11', 'R12', 'R13', 'R14', 'R15'];

function command(program, args) {
  const result = spawnSync(program, args, {encoding:null, timeout:120000, maxBuffer:16 * 1024 * 1024});
  if (result.error || result.status !== 0) {
    throw Error(`${program} failed (${result.status ?? result.signal ?? result.error})\n` +
      `${result.stdout ?? ''}${result.stderr ?? ''}`);
  }
  return result;
}

assert.equal(command('git', ['-C', fex, 'rev-parse', 'HEAD']).stdout.toString().trim(), revision,
  'FEX ASM inputs must come from the pinned revision');
fs.mkdirSync(output, {recursive:true});
let failures = 0;
for (const name of cases) {
  const source = path.join(fex, 'unittests', 'ASM', name);
  let original = '';
  try {
    original = fs.readFileSync(source, 'utf8');
    const config = original.match(/^\s*%ifdef\s+CONFIG[^\n]*\n([\s\S]*?)^\s*%endif\b/m);
    assert.ok(config, 'missing FEX CONFIG');
    const expected = JSON.parse(config[1]);
    assert.deepEqual(Object.keys(expected), ['RegData'], 'unsupported FEX CONFIG fields');
    assert.ok(Object.keys(expected.RegData).length > 0, 'no expected registers');
    for (const [reg, value] of Object.entries(expected.RegData)) {
      assert.ok(registers.includes(reg) && /^0x[0-9a-f]+$/i.test(value), `invalid register expectation ${reg}`);
      assert.ok(BigInt(value) <= 0xffff_ffff_ffff_ffffn);
    }
    assert.equal([...original.matchAll(/^\s*hlt\s*(?:;[^\n]*)?$/gim)].length, 1, 'expected one HLT sentinel');
    assert.ok(!/["\\\r\n]/.test(source), 'unsupported NASM include path');
    const stem = path.join(output, path.basename(name, '.asm'));
    const wrapper = `${stem}.asm`, object = `${stem}.o`, elf = `${stem}.elf`;
    // Include the upstream file verbatim. Only its terminating HLT is expanded
    // into a jump to a register capture and the runner's write/exit adapter.
    const stores = registers.map((reg, i) => `  mov [rel fex_regs + ${i * 8}], ${reg}`).join('\n');
    fs.writeFileSync(wrapper, `bits 64\ndefault rel\nglobal _start\n` +
      `%macro hlt 0\n  jmp fex_finish\n%endmacro\nsection .text\n_start:\n` +
      `  xor r15d, r15d\n%include "${source}"\nfex_finish:\n${stores}\n` +
      `  mov eax, 1\n  mov edi, 1\n  lea rsi, [rel fex_regs]\n  mov edx, ${registers.length * 8}\n` +
      `  syscall\n  mov eax, 60\n  xor edi, edi\n  syscall\nsection .bss\nalign 8\n` +
      `fex_regs: resq ${registers.length}\n`);
    command('nasm', ['-f', 'elf64', '-o', object, wrapper]);
    command('ld', ['-m', 'elf_x86_64', '-static', '--build-id=none', '-o', elf, object]);
    const run = command(process.execPath, [runner, probe, elf]);
    assert.equal(run.stdout.length, registers.length * 8, `unexpected register output\n${run.stderr}`);
    for (const [reg, value] of Object.entries(expected.RegData)) {
      const actual = run.stdout.readBigUInt64LE(registers.indexOf(reg) * 8);
      assert.equal(actual, BigInt(value), `${reg}: expected ${value}, got 0x${actual.toString(16)}`);
    }
    console.log(`FEX ${revision} ${name}: ${Object.keys(expected.RegData).length} registers matched through Wasm`);
  } catch (error) {
    ++failures;
    console.error(`FEX ASM failed: ${source}\n${error.stack ?? error}\n--- original ASM ---\n${original}`);
  }
}
if (failures) process.exitCode = 1;
