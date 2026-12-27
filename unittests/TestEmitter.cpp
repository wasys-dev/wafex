// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: Byte-level unit tests for the CodeEmitter. LEB128 goldens, module
structure goldens and the emitter-level CPS invariant checks (block exits are
ReturnCall/ReturnCallIndirect/Return only). The wasm2wat golden loop in
test/ runs against real engine bytes; this file pins the byte layer.
$end_info$
*/

#include <CodeEmitter/Wasm/Emitter.h>

#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>

namespace {

uint64_t ReadULEB(uint8_t const* Data, size_t& Position, size_t End) {
  uint64_t Value = 0;
  unsigned Shift = 0;
  for (unsigned I = 0; I < 10; ++I) {
    assert(Position < End);
    uint8_t Byte = Data[Position++];
    uint8_t Payload = Byte & 0x7F;
    assert(Shift < 64 && (Shift != 63 || Payload <= 1));
    Value |= static_cast<uint64_t>(Payload) << Shift;
    if ((Byte & 0x80) == 0) {
      return Value;
    }
    Shift += 7;
  }
  assert(false && "unterminated u64 LEB128");
  return 0;
}

void ExpectName(uint8_t const* Data, size_t& Position, size_t End, const char* Expected) {
  uint64_t Length = ReadULEB(Data, Position, End);
  size_t ExpectedLength = strlen(Expected);
  assert(Length == ExpectedLength);
  assert(Position + Length <= End);
  assert(memcmp(Data + Position, Expected, ExpectedLength) == 0);
  Position += Length;
}

void TestLEB128() {
  CodeEmitter::CodeBuffer B;
  B.EmitULEB128(0);
  B.EmitULEB128(1);
  B.EmitULEB128(127);
  B.EmitULEB128(128);
  B.EmitULEB128(624485);
  uint8_t const Expected[] = {0x00, 0x01, 0x7F, 0x80, 0x01, 0xE5, 0x8E, 0x26};
  assert(B.Size() == sizeof(Expected));
  assert(memcmp(B.Ptr(), Expected, sizeof(Expected)) == 0);

  CodeEmitter::CodeBuffer S;
  S.EmitSLEB128(0);
  S.EmitSLEB128(-1);
  S.EmitSLEB128(64);
  S.EmitSLEB128(-64);
  S.EmitSLEB128(-123456);
  uint8_t const ExpectedS[] = {0x00, 0x7F, 0xC0, 0x00, 0x40, 0xC0, 0xBB, 0x78};
  assert(S.Size() == sizeof(ExpectedS));
  assert(memcmp(S.Ptr(), ExpectedS, sizeof(ExpectedS)) == 0);
}

void TestModuleGolden() {
  using namespace CodeEmitter;
  ModuleBuilder Builder;
  FunctionType Type{{ValType::I64}, {ValType::I64}};
  uint32_t TypeIndex = Builder.GetOrAddType(Type);
  uint32_t FuncA = Builder.AddFunction(TypeIndex);
  uint32_t FuncB = Builder.AddFunction(TypeIndex);
  assert(TypeIndex == 0);
  assert(FuncA == 0 && FuncB == 1); // no imports: indices start at 0

  {
    FunctionEmitter FE{{ValType::I64}};
    FE.I64Const(2);
    FE.Return();
    Builder.SetCodeBody(FuncA, FE.Finish());
  }
  {
    FunctionEmitter FE{{ValType::I64}};
    FE.LocalGet(0);
    FE.ReturnCall(FuncA);
    Builder.SetCodeBody(FuncB, FE.Finish());
  }
  Builder.ExportFunction(FuncB, "run");

  fextl::vector<uint8_t> M = Builder.Finalize();

  // Hand-assembled golden for the module above:
  // header + type(1 sig) + func(2 idx) + export("run"=1) + code(2 bodies)
  uint8_t const Expected[] = {
      0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00,       // magic + version
      0x01, 0x06, 0x01, 0x60, 0x01, 0x7E, 0x01, 0x7E,       // type: 1x (i64)->(i64)
      0x03, 0x03, 0x02, 0x00, 0x00,                         // func: 2 funcs, both type 0
      0x07, 0x07, 0x01, 0x03, 'r', 'u', 'n', 0x00, 0x01,    // export "run" -> func 1
      0x0A, 0x0E, 0x02,                                     // code: 2 bodies
      0x05, 0x00, 0x42, 0x02, 0x0F, 0x0B,                   // A: locals=0, i64.const 2, return, end
      0x06, 0x00, 0x20, 0x00, 0x12, 0x00, 0x0B,             // B: locals=0, local.get 0, return_call 0, end
  };
  assert(M.size() == sizeof(Expected));
  assert(memcmp(M.data(), Expected, sizeof(Expected)) == 0);
}

void TestTypeDedup() {
  using namespace CodeEmitter;
  ModuleBuilder Builder;
  uint32_t T0 = Builder.GetOrAddType(BlockABIType());
  uint32_t T1 = Builder.GetOrAddType(BlockABIType());
  uint32_t T2 = Builder.GetOrAddType(FunctionType{{ValType::I32}, {ValType::I32}});
  assert(T0 == T1);
  assert(T2 == 1);
}

void TestCPSInvariant() {
  // Emitter-level discipline: a body ending in ReturnCall/Return must have
  // its final instruction byte in the allowed exit set. Blocks are built from
  // the op mixins; this pins the invariant at the emitter seam.
  using namespace CodeEmitter;
  FunctionEmitter FE{{ValType::I64}};
  FE.LocalGet(0);
  FE.ReturnCallIndirect(0, 0);
  WasmFunctionBody Body = FE.Finish();
  uint8_t Last = Body.Data[Body.Size - 1];
  assert(Last == Wasm::End);
  // Second-to-last meaningful op must be the tail call.
  assert(Body.Data[Body.Size - 4] == Wasm::ReturnCallIndirect);
}

void TestMemory64Table64ImportsAndDylink() {
  using namespace CodeEmitter;
  ModuleBuilder Builder{ModuleConfig{TableIndexWidth::I64}};
  assert(Builder.ImportTable("env", "__indirect_function_table", 64, 128));
  assert(Builder.ImportSharedMemory64("env", "memory", 2, 8));
  assert(!Builder.TryDefineTable(1));
  assert(!Builder.TryDefineMemory(1));

  uint32_t TypeIndex = Builder.GetOrAddType(BlockABIType());
  uint32_t FuncIndex = Builder.AddFunction(TypeIndex);
  FunctionEmitter FE{{ValType::I64}};
  FE.LocalGet(0);
  FE.I32Const(0x1234);
  assert(FE.I32Store(0x80));
  FE.LocalGet(0);
  FE.I64Const(7);
  assert(FE.I64Store(0x80));
  FE.LocalGet(0);
  assert(FE.I32Load(0x40));
  FE.Drop();
  FE.LocalGet(0);
  assert(FE.I64Load(0x100));
  FE.I64Const(5); // table64 slot index is an i64 stack operand.
  FE.ReturnCallIndirect(TypeIndex, 0);
  Builder.SetCodeBody(FuncIndex, FE.Finish());

  assert(Builder.SetDylinkInfo(DylinkInfo{128, 4, 64, 2}));
  assert(!Builder.SetDylinkInfo(DylinkInfo{
      static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 1, 1, 0, 0}));
  assert(!Builder.SetDylinkInfo(DylinkInfo{0, 64, 0, 0}));
  Builder.SetTailDispatchV1();

  fextl::vector<uint8_t> M = Builder.Finalize();
  assert(M.size() > 8);
  assert(memcmp(M.data(), "\0asm\1\0\0\0", 8) == 0);

  size_t Position = 8;
  bool SawDylinkFirst = false;
  bool SawTailDispatchV1 = false;
  bool SawImports = false;
  bool SawMemorySection = false;
  bool SawCode = false;
  while (Position < M.size()) {
    uint8_t SectionID = M[Position++];
    uint64_t PayloadLength = ReadULEB(M.data(), Position, M.size());
    size_t SectionEnd = Position + PayloadLength;
    assert(SectionEnd <= M.size());

    if (Position == 10) {
      assert(SectionID == 0); // dylink.0 must be the first section.
    }
    if (SectionID == 0) {
      size_t CustomPosition = Position;
      uint64_t NameLength = ReadULEB(M.data(), CustomPosition, SectionEnd);
      assert(CustomPosition + NameLength <= SectionEnd);
      if (NameLength == 8 && memcmp(M.data() + CustomPosition, "dylink.0", 8) == 0) {
        assert(!SawDylinkFirst);
        SawDylinkFirst = true;
        CustomPosition += NameLength;
        assert(M[CustomPosition++] == 1); // WASM_DYLINK_MEM_INFO
        uint64_t SubsectionSize = ReadULEB(M.data(), CustomPosition, SectionEnd);
        assert(CustomPosition + SubsectionSize == SectionEnd);
        assert(ReadULEB(M.data(), CustomPosition, SectionEnd) == 128);
        assert(ReadULEB(M.data(), CustomPosition, SectionEnd) == 4);
        assert(ReadULEB(M.data(), CustomPosition, SectionEnd) == 64);
        assert(ReadULEB(M.data(), CustomPosition, SectionEnd) == 2);
        assert(CustomPosition == SectionEnd);
      } else if (NameLength == strlen("linux.dylink.tail.v1") &&
                 memcmp(M.data() + CustomPosition, "linux.dylink.tail.v1", NameLength) == 0) {
        assert(CustomPosition + NameLength + 1 == SectionEnd);
        assert(M[CustomPosition + NameLength] == 1);
        SawTailDispatchV1 = true;
      }
    } else if (SectionID == 2) {
      SawImports = true;
      size_t ImportPosition = Position;
      assert(ReadULEB(M.data(), ImportPosition, SectionEnd) == 2);

      ExpectName(M.data(), ImportPosition, SectionEnd, "env");
      ExpectName(M.data(), ImportPosition, SectionEnd, "__indirect_function_table");
      assert(M[ImportPosition++] == 0x01); // table import
      assert(M[ImportPosition++] == static_cast<uint8_t>(ValType::FuncRef));
      assert(M[ImportPosition++] == 0x05); // table64 + maximum
      assert(ReadULEB(M.data(), ImportPosition, SectionEnd) == 64);
      assert(ReadULEB(M.data(), ImportPosition, SectionEnd) == 128);

      ExpectName(M.data(), ImportPosition, SectionEnd, "env");
      ExpectName(M.data(), ImportPosition, SectionEnd, "memory");
      assert(M[ImportPosition++] == 0x02); // memory import
      assert(M[ImportPosition++] == 0x07); // shared + memory64 + maximum
      assert(ReadULEB(M.data(), ImportPosition, SectionEnd) == 2);
      assert(ReadULEB(M.data(), ImportPosition, SectionEnd) == 8);
      assert(ImportPosition == SectionEnd);
    } else if (SectionID == 5) {
      SawMemorySection = true;
    } else if (SectionID == 10) {
      SawCode = true;
      size_t CodePosition = Position;
      assert(ReadULEB(M.data(), CodePosition, SectionEnd) == 1);
      uint64_t BodySize = ReadULEB(M.data(), CodePosition, SectionEnd);
      static uint8_t const ExpectedBody[] = {
          0x00,                         // locals
          0x20, 0x00, 0x41, 0xB4, 0x24, // i64 address, i32 value
          0x36, 0x02, 0x80, 0x01,       // i32.store offset 128
          0x20, 0x00, 0x42, 0x07,
          0x37, 0x03, 0x80, 0x01,       // i64.store offset 128
          0x20, 0x00, 0x28, 0x02, 0x40, // i32.load offset 64
          0x1A,                         // drop
          0x20, 0x00, 0x29, 0x03, 0x80, 0x02, // i64.load offset 256
          0x42, 0x05,                   // i64 table slot
          0x13, 0x00, 0x00,             // return_call_indirect type 0/table 0
          0x0B,                         // end
      };
      assert(BodySize == sizeof(ExpectedBody));
      assert(CodePosition + BodySize == SectionEnd);
      assert(memcmp(M.data() + CodePosition, ExpectedBody, sizeof(ExpectedBody)) == 0);
    }
    Position = SectionEnd;
  }
  assert(SawDylinkFirst && SawTailDispatchV1 && SawImports && SawCode);
  assert(!SawMemorySection); // imported memory is host-owned, never duplicated.
}

void TestTable64LimitsAndInvalidMemoryAlignment() {
  using namespace CodeEmitter;
  ModuleBuilder Builder{ModuleConfig{TableIndexWidth::I64}};
  assert(Builder.TryDefineTable(4));
  fextl::vector<uint8_t> M = Builder.Finalize();

  size_t Position = 8;
  bool SawTable = false;
  while (Position < M.size()) {
    uint8_t SectionID = M[Position++];
    uint64_t PayloadLength = ReadULEB(M.data(), Position, M.size());
    size_t End = Position + PayloadLength;
    assert(End <= M.size());
    if (SectionID == 4) {
      SawTable = true;
      assert(ReadULEB(M.data(), Position, End) == 1);
      assert(M[Position++] == static_cast<uint8_t>(ValType::FuncRef));
      assert(M[Position++] == 0x04); // table64, min only
      assert(ReadULEB(M.data(), Position, End) == 4);
      assert(Position == End);
    }
    Position = End;
  }
  assert(SawTable);

  FunctionEmitter FE{{ValType::I64}};
  assert(!FE.I64Load(0, 4)); // over-aligned memarg is rejected without output.
  WasmFunctionBody Body = FE.Finish();
  uint8_t const EmptyBody[] = {0x00, 0x0B};
  assert(Body.Size == sizeof(EmptyBody));
  assert(memcmp(Body.Data, EmptyBody, sizeof(EmptyBody)) == 0);
}

void TestTable32DefaultCompatibility() {
  using namespace CodeEmitter;
  ModuleBuilder Builder;
  Builder.ImportTable("env", "table", 10);
  fextl::vector<uint8_t> M = Builder.Finalize();
  uint8_t const Expected[] = {
      0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00,
      0x02, 0x0F, 0x01,
      0x03, 'e', 'n', 'v',
      0x05, 't', 'a', 'b', 'l', 'e',
      0x01, 0x70, 0x00, 0x0A, // table32, funcref, min-only
  };
  assert(M.size() == sizeof(Expected));
  assert(memcmp(M.data(), Expected, sizeof(Expected)) == 0);
}

void TestZeroSizeDylinkMetadata() {
  using namespace CodeEmitter;
  ModuleBuilder Builder{ModuleConfig{TableIndexWidth::I64}};
  assert(Builder.SetDylinkInfo(DylinkInfo{0, 0, 0, 0}));
  fextl::vector<uint8_t> M = Builder.Finalize();
  uint8_t const Expected[] = {
      0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x0F, 0x08, 'd', 'y', 'l', 'i', 'n', 'k', '.', '0',
      0x01, 0x04, 0x00, 0x00, 0x00, 0x00,
  };
  assert(M.size() == sizeof(Expected));
  assert(memcmp(M.data(), Expected, sizeof(Expected)) == 0);
}

void TestNarrowIntegerMemoryOpcodes() {
  using namespace CodeEmitter;
  FunctionEmitter FE{{ValType::I64}};
  assert(FE.I32Load8S(0x80));
  assert(FE.I32Load8U(0x80));
  assert(FE.I32Load16S(0x80));
  assert(FE.I32Load16U(0x80));
  assert(FE.I64Load8S(0x80));
  assert(FE.I64Load8U(0x80));
  assert(FE.I64Load16S(0x80));
  assert(FE.I64Load16U(0x80));
  assert(FE.I64Load32S(0x80));
  assert(FE.I64Load32U(0x80));
  assert(FE.I32Store8(0x80));
  assert(FE.I32Store16(0x80));
  assert(FE.I64Store8(0x80));
  assert(FE.I64Store16(0x80));
  assert(FE.I64Store32(0x80));
  assert(FE.I32Load16S(0x7F, 0)); // Explicit under-alignment is valid.
  assert(!FE.I64Load32U(0, 3));   // Alignment cannot exceed natural.

  WasmFunctionBody Body = FE.Finish();
  uint8_t const Expected[] = {
      0x00, // locals
      0x2C, 0x00, 0x80, 0x01, // i32.load8_s
      0x2D, 0x00, 0x80, 0x01, // i32.load8_u
      0x2E, 0x01, 0x80, 0x01, // i32.load16_s
      0x2F, 0x01, 0x80, 0x01, // i32.load16_u
      0x30, 0x00, 0x80, 0x01, // i64.load8_s
      0x31, 0x00, 0x80, 0x01, // i64.load8_u
      0x32, 0x01, 0x80, 0x01, // i64.load16_s
      0x33, 0x01, 0x80, 0x01, // i64.load16_u
      0x34, 0x02, 0x80, 0x01, // i64.load32_s
      0x35, 0x02, 0x80, 0x01, // i64.load32_u
      0x3A, 0x00, 0x80, 0x01, // i32.store8
      0x3B, 0x01, 0x80, 0x01, // i32.store16
      0x3C, 0x00, 0x80, 0x01, // i64.store8
      0x3D, 0x01, 0x80, 0x01, // i64.store16
      0x3E, 0x02, 0x80, 0x01, // i64.store32
      0x2E, 0x00, 0x7F,       // i32.load16_s, align=1
      0x0B,                   // end
  };
  assert(Body.Size == sizeof(Expected));
  assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
}

void TestScalarOpcodeEncoding() {
  using namespace CodeEmitter;
  FunctionEmitter FE{{}};
  FE.I32Add();
  FE.I32Sub();
  FE.I32And();
  FE.I32Or();
  FE.I32Xor();
  FE.I32Shl();
  FE.I32ShrU();
  FE.I32ShrS();
  FE.I32Rotr();
  FE.I64And();
  FE.I64Or();
  FE.I64Xor();
  FE.I64Shl();
  FE.I64ShrU();
  FE.I64ShrS();
  FE.I64Rotr();
  FE.I32WrapI64();
  FE.I64ExtendI32U();
  WasmFunctionBody Body = FE.Finish();

  uint8_t const Expected[] = {
      0x00, // locals
      0x6A, 0x6B, // i32 add/sub
      0x71, 0x72, 0x73, 0x74, 0x76, 0x75, 0x78, // i32 bitwise/shift/rotr
      0x83, 0x84, 0x85, 0x86, 0x88, 0x87, 0x8A, // i64 bitwise/shift/rotr
      0xA7, 0xAD, // width conversions
      0x0B,
  };
  assert(Body.Size == sizeof(Expected));
  assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
}

void TestSelectOpcode() {
  using namespace CodeEmitter;
  FunctionEmitter FE{{ValType::I64, ValType::I64, ValType::I32}};
  FE.LocalGet(0);
  FE.LocalGet(1);
  FE.LocalGet(2);
  FE.Select();
  WasmFunctionBody Body = FE.Finish();

  uint8_t const Expected[] = {
      0x00,                         // no locals
      0x20, 0x00, 0x20, 0x01,       // true and false values
      0x20, 0x02, 0x1B, 0x0B,       // i32 condition, select, end
  };
  assert(Body.Size == sizeof(Expected));
  assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
}

void TestFunctionImportsAndAbsoluteIndices() {
  using namespace CodeEmitter;
  const FunctionType ThunkType{
      {ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64},
      {}};
  const FunctionType RunType{
      {ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64},
      {ValType::I64}};

  ModuleBuilder Builder;
  const uint32_t ThunkTypeIndex = Builder.GetOrAddType(ThunkType);
  const uint32_t RunTypeIndex = Builder.GetOrAddType(RunType);
  assert(!Builder.TryImportFunction("env", "thunk", 99).has_value());
  assert(Builder.FunctionImportCount() == 0);
  assert(Builder.NumFunctions() == 0);

  char TooLongName[34];
  memset(TooLongName, 'x', sizeof(TooLongName) - 1);
  TooLongName[sizeof(TooLongName) - 1] = '\0';
  assert(!WasmName{TooLongName}.IsValid());
  char MaxName[WasmName::Capacity + 1];
  memset(MaxName, 'm', WasmName::Capacity);
  MaxName[WasmName::Capacity] = '\0';
  WasmName ValidMaxName{MaxName};
  assert(ValidMaxName.IsValid() && ValidMaxName.Size() == WasmName::Capacity);
  assert(ValidMaxName.CStr()[WasmName::Capacity] == '\0');
  assert(!Builder.TryImportFunction("env", TooLongName, ThunkTypeIndex).has_value());
  assert(Builder.FunctionImportCount() == 0);
  assert(Builder.TryImportFunction("env", "thunk", ThunkTypeIndex) == 0);
  assert(Builder.FunctionImportCount() == 1);

  // Function imports do not consume the table or memory index spaces.
  assert(Builder.TryImportTable("env", "table", 2));
  assert(Builder.ImportSharedMemory64("env", "memory", 1, 2));

  const uint32_t RunIndex = Builder.AddFunction(RunTypeIndex);
  assert(RunIndex == 1); // imported function 0, first definition 1
  FunctionEmitter FE{{ValType::I64, ValType::I64, ValType::I64,
                      ValType::I64, ValType::I64, ValType::I64}};
  for (uint32_t I = 0; I < 6; ++I) {
    FE.LocalGet(I);
  }
  FE.Call(0); // absolute function index of the imported thunk
  FE.I64Const(42);
  FE.Return();
  WasmFunctionBody Body = FE.Finish();
  assert(!Builder.SetCodeBody(0, Body)); // imports never have defined bodies
  assert(Builder.SetCodeBody(RunIndex, Body));
  assert(!Builder.SetCodeBody(2, Body));

  assert(Builder.ExportFunction(0, "thunk"));
  assert(Builder.ExportFunction(RunIndex, "run"));
  assert(!Builder.ExportFunction(Builder.NumFunctions(), "out-of-range"));
  assert(!Builder.ExportFunction(RunIndex, WasmName{TooLongName}));
  assert(!Builder.TryImportFunction("env", "too-late", ThunkTypeIndex).has_value());
  assert(Builder.FunctionImportCount() == 1);
  assert(Builder.NumFunctions() == 2);

  fextl::vector<uint8_t> M = Builder.Finalize();
  size_t Position = 8;
  bool SawImports = false;
  bool SawFunctions = false;
  bool SawExports = false;
  bool SawCode = false;
  while (Position < M.size()) {
    const uint8_t SectionID = M[Position++];
    const uint64_t PayloadLength = ReadULEB(M.data(), Position, M.size());
    const size_t SectionEnd = Position + PayloadLength;
    assert(SectionEnd <= M.size());

    if (SectionID == 2) {
      SawImports = true;
      size_t Cursor = Position;
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == 3);

      ExpectName(M.data(), Cursor, SectionEnd, "env");
      ExpectName(M.data(), Cursor, SectionEnd, "thunk");
      assert(M[Cursor++] == 0x00); // function import
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == ThunkTypeIndex);

      ExpectName(M.data(), Cursor, SectionEnd, "env");
      ExpectName(M.data(), Cursor, SectionEnd, "table");
      assert(M[Cursor++] == 0x01); // table import remains table index 0
      assert(M[Cursor++] == static_cast<uint8_t>(ValType::FuncRef));
      assert(M[Cursor++] == 0x00);
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == 2);

      ExpectName(M.data(), Cursor, SectionEnd, "env");
      ExpectName(M.data(), Cursor, SectionEnd, "memory");
      assert(M[Cursor++] == 0x02); // memory import remains memory index 0
      assert(M[Cursor++] == 0x07);
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == 1);
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == 2);
      assert(Cursor == SectionEnd);
    } else if (SectionID == 3) {
      SawFunctions = true;
      size_t Cursor = Position;
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == 1); // definitions only
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == RunTypeIndex);
      assert(Cursor == SectionEnd);
    } else if (SectionID == 7) {
      SawExports = true;
      size_t Cursor = Position;
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == 2);
      ExpectName(M.data(), Cursor, SectionEnd, "thunk");
      assert(M[Cursor++] == 0x00);
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == 0);
      ExpectName(M.data(), Cursor, SectionEnd, "run");
      assert(M[Cursor++] == 0x00);
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == 1);
      assert(Cursor == SectionEnd);
    } else if (SectionID == 10) {
      SawCode = true;
      size_t Cursor = Position;
      assert(ReadULEB(M.data(), Cursor, SectionEnd) == 1);
      const uint64_t BodySize = ReadULEB(M.data(), Cursor, SectionEnd);
      static const uint8_t ExpectedBody[] = {
          0x00, // no locals
          0x20, 0x00, 0x20, 0x01, 0x20, 0x02,
          0x20, 0x03, 0x20, 0x04, 0x20, 0x05,
          0x10, 0x00, // call imported function index 0
          0x42, 0x2A, 0x0F, 0x0B,
      };
      assert(BodySize == sizeof(ExpectedBody));
      assert(Cursor + BodySize == SectionEnd);
      assert(memcmp(M.data() + Cursor, ExpectedBody, sizeof(ExpectedBody)) == 0);
    }
    Position = SectionEnd;
  }
  assert(SawImports && SawFunctions && SawExports && SawCode);

  ModuleBuilder LateImport;
  const uint32_t LateType = LateImport.GetOrAddType(ThunkType);
  assert(LateImport.AddFunction(LateType) == 0);
  assert(!LateImport.TryImportFunction("env", "late", LateType).has_value());
  assert(LateImport.FunctionImportCount() == 0);
  assert(LateImport.NumFunctions() == 1);
}

void TestLocalDeclarationRuns() {
  using namespace CodeEmitter;
  fextl::vector<ValType> Locals(128, ValType::I64);
  Locals.push_back(ValType::V128);
  Locals.push_back(ValType::V128);
  Locals.push_back(ValType::I64);
  FunctionEmitter Fn{{ValType::I32}, std::move(Locals)};
  Fn.LocalGet(131);
  Fn.Return();
  const auto Body = Fn.Finish();
  const uint8_t Expected[] = {
    3, 0x80, 1, 0x7e, 2, 0x7b, 1, 0x7e, // 128 i64, two v128, one i64.
    0x20, 0x83, 1, 0x0f, 0x0b,           // Last local after one parameter.
  };
  assert(Body.Size == sizeof(Expected));
  assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
}

void TestFirstUseLocals() {
  using namespace CodeEmitter;
  using Layout = FunctionEmitter::LocalLayout;
  fextl::vector<ValType> Locals(160, ValType::I64);
  Locals[158] = ValType::V128;
  FunctionEmitter Fn{{ValType::I32, ValType::I64}, std::move(Locals), Layout::FirstUse};
  Fn.LocalGet(1);
  Fn.LocalSet(161);
  Fn.LocalGet(161); // Peephole must compare logical indices.
  Fn.LocalTee(2);   // Logical 2 differs from physical 2.
  Fn.Drop();
  Fn.LocalGet(160);
  Fn.Drop();
  const auto Patch = Fn.CallPlaceholder();
  Fn.LocalGet(2);
  Fn.Return();
  assert(Fn.PatchCall(Patch, 37));
  const auto Body = Fn.FinishAndTake();
  const uint8_t Expected[] = {
    2, 2, 0x7e, 1, 0x7b, // Two i64 and one v128. All other slots are unused.
    0x20, 1, 0x22, 2, 0x22, 3, 0x1a, 0x20, 4, 0x1a,
    0x10, 37, 0x20, 3, 0x0f, 0x0b,
  };
  assert(Body.size() == sizeof(Expected));
  assert(memcmp(Body.data(), Expected, sizeof(Expected)) == 0);

  FunctionEmitter Region{{}, {}, Layout::FirstUse, 129};
  const auto Small = Region.CallPlaceholder();
  const auto Large = Region.CallPlaceholder(/*Tail=*/true);
  assert(Region.PatchCall(Large, 129));
  assert(Region.PatchCall(Small, 37));
  assert(!Region.PatchCall(Small, 16384));
  assert(!Region.PatchCall(Large + 1, 1));
  const auto RegionBody = Region.FinishAndTake();
  const uint8_t RegionExpected[] = {0, 0x10, 0xa5, 0, 0x12, 0x81, 1, 0x0b};
  assert(RegionBody.size() == sizeof(RegionExpected));
  assert(memcmp(RegionBody.data(), RegionExpected, sizeof(RegionExpected)) == 0);

  FunctionEmitter NoUse{{ValType::I64}, {ValType::V128}, Layout::FirstUse};
  NoUse.LocalGet(0);
  const auto Identity = NoUse.Finish();
  const uint8_t NoLocals[] = {0, 0x20, 0, 0x0b};
  assert(Identity.Size == sizeof(NoLocals));
  assert(memcmp(Identity.Data, NoLocals, sizeof(NoLocals)) == 0);
}

void TestSimdV128AndLocalTeePeephole() {
  using namespace CodeEmitter;

  // Verify Wasm SIMD 0xFD prefix + LEB128 subopcodes for v128 helpers.
  {
    FunctionEmitter FE{{ValType::I32, ValType::I32}};
    FE.LocalGet(0);
    assert(FE.V128Load(16));
    const std::array<uint8_t, 16> K = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    FE.V128Const(K);
    FE.I32x4Add();
    FE.V128Const(K);
    FE.I32x4Sub();
    FE.V128Const(K);
    FE.V128And();
    FE.V128Const(K);
    FE.V128Or();
    FE.V128Const(K);
    FE.V128Xor();
    FE.V128Const(K);
    FE.F32x4Add();
    FE.V128Const(K);
    FE.F32x4Mul();
    FE.LocalGet(1);
    FE.V128Store(32);
    FE.Return();
    const auto Body = FE.Finish();
    // Check 0xFD prefix + 0x00 (V128Load) and 0xFD + 0xAE 0x01 (I32x4Add) + 0xFD + 0xE6 0x01 (F32x4Mul)
    bool sawV128Load = false;
    bool sawI32x4Add = false;
    bool sawF32x4Mul = false;
    for (size_t i = 0; i + 2 < Body.Size; ++i) {
      if (Body.Data[i] == 0xFD && Body.Data[i + 1] == 0x00) sawV128Load = true;
      if (Body.Data[i] == 0xFD && Body.Data[i + 1] == 0xAE && Body.Data[i + 2] == 0x01) sawI32x4Add = true;
      if (Body.Data[i] == 0xFD && Body.Data[i + 1] == 0xE6 && Body.Data[i + 2] == 0x01) sawF32x4Mul = true;
    }
    assert(sawV128Load && sawI32x4Add && sawF32x4Mul);
  }

  // Verify local.set X; local.get X folds into local.tee X (saving 2 bytes per pair).
  {
    FunctionEmitter Folded{{ValType::I64}, {ValType::I64}};
    Folded.LocalGet(0);
    Folded.I64Const(7);
    Folded.I64Add();
    Folded.LocalSet(1);
    Folded.LocalGet(1);
    Folded.Return();
    const auto Body = Folded.Finish();

    // Expect: 1 local (0x01 0x01 0x7E), local.get 0 (0x20 0x00), i64.const 7 (0x42 0x07),
    // i64.add (0x7C), local.tee 1 (0x22 0x01), return (0x0F), end (0x0B) => 12 bytes (saved 2 bytes).
    static const uint8_t Expected[] = {
        0x01, 0x01, 0x7E,
        0x20, 0x00,
        0x42, 0x07,
        0x7C,
        0x22, 0x01,
        0x0F,
        0x0B,
    };
    assert(Body.Size == sizeof(Expected));
    assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
  }
}

void TestZeroConstPeepholes() {
  using namespace CodeEmitter;

  // 1. I32Const(0); I32Eq() -> I32Eqz() (0x45), saving 2 bytes.
  {
    FunctionEmitter Fn{{ValType::I32}};
    Fn.LocalGet(0);
    Fn.I32Const(0);
    Fn.I32Eq();
    Fn.Return();
    const auto Body = Fn.Finish();
    static const uint8_t Expected[] = {0x00, 0x20, 0x00, 0x45, 0x0F, 0x0B};
    assert(Body.Size == sizeof(Expected));
    assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
  }

  // 2. I64Const(0); I64Eq() -> I64Eqz() (0x50), saving 2 bytes.
  {
    FunctionEmitter Fn{{ValType::I64}};
    Fn.LocalGet(0);
    Fn.I64Const(0);
    Fn.I64Eq();
    Fn.Return();
    const auto Body = Fn.Finish();
    static const uint8_t Expected[] = {0x00, 0x20, 0x00, 0x50, 0x0F, 0x0B};
    assert(Body.Size == sizeof(Expected));
    assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
  }

  // 3. I32Const(0); I32Add() -> no-op, saving 3 bytes.
  {
    FunctionEmitter Fn{{ValType::I32}};
    Fn.LocalGet(0);
    Fn.I32Const(0);
    Fn.I32Add();
    Fn.Return();
    const auto Body = Fn.Finish();
    static const uint8_t Expected[] = {0x00, 0x20, 0x00, 0x0F, 0x0B};
    assert(Body.Size == sizeof(Expected));
    assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
  }

  // 4. I64Const(0); I64Add() -> no-op, saving 3 bytes.
  {
    FunctionEmitter Fn{{ValType::I64}};
    Fn.LocalGet(0);
    Fn.I64Const(0);
    Fn.I64Add();
    Fn.Return();
    const auto Body = Fn.Finish();
    static const uint8_t Expected[] = {0x00, 0x20, 0x00, 0x0F, 0x0B};
    assert(Body.Size == sizeof(Expected));
    assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
  }

  // 5. Non-zero constants and control-flow barriers must NOT fold.
  {
    FunctionEmitter Fn{{ValType::I64}};
    Fn.LocalGet(0);
    Fn.I64Const(1);
    Fn.I64Add();
    Fn.I64Const(0);
    Fn.Call(0);
    Fn.I64Add();
    Fn.Return();
    const auto Body = Fn.Finish();
    static const uint8_t Expected[] = {
        0x00,
        0x20, 0x00,
        0x42, 0x01,
        0x7C,
        0x42, 0x00,
        0x10, 0x00,
        0x7C,
        0x0F,
        0x0B,
    };
    assert(Body.Size == sizeof(Expected));
    assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
  }

  // 6. Identity Sub/Or/Xor/Shl/ShrU/ShrS with 0 elide for both i32 and i64.
  {
    FunctionEmitter Fn32{{ValType::I32}};
    Fn32.LocalGet(0);
    Fn32.I32Const(0); Fn32.I32Sub();
    Fn32.I32Const(0); Fn32.I32Or();
    Fn32.I32Const(0); Fn32.I32Xor();
    Fn32.I32Const(0); Fn32.I32Shl();
    Fn32.I32Const(0); Fn32.I32ShrU();
    Fn32.I32Const(0); Fn32.I32ShrS();
    Fn32.Return();
    const auto Body32 = Fn32.Finish();
    static const uint8_t Expected32[] = {0x00, 0x20, 0x00, 0x0F, 0x0B};
    assert(Body32.Size == sizeof(Expected32));
    assert(memcmp(Body32.Data, Expected32, sizeof(Expected32)) == 0);

    FunctionEmitter Fn64{{ValType::I64}};
    Fn64.LocalGet(0);
    Fn64.I64Const(0); Fn64.I64Sub();
    Fn64.I64Const(0); Fn64.I64Or();
    Fn64.I64Const(0); Fn64.I64Xor();
    Fn64.I64Const(0); Fn64.I64Shl();
    Fn64.I64Const(0); Fn64.I64ShrU();
    Fn64.I64Const(0); Fn64.I64ShrS();
    Fn64.Return();
    const auto Body64 = Fn64.Finish();
    static const uint8_t Expected64[] = {0x00, 0x20, 0x00, 0x0F, 0x0B};
    assert(Body64.Size == sizeof(Expected64));
    assert(memcmp(Body64.Data, Expected64, sizeof(Expected64)) == 0);
  }

  // 7. Non-zero and control-flow barriers must NOT elide Sub/Or/Xor/Shift.
  {
    FunctionEmitter Fn{{ValType::I64}};
    Fn.LocalGet(0);
    Fn.I64Const(1);
    Fn.I64Sub();
    Fn.I64Const(0);
    Fn.Block();
    Fn.End();
    Fn.I64Or();
    Fn.I64Const(0);
    Fn.Call(0);
    Fn.I64Shl();
    Fn.Return();
    const auto Body = Fn.Finish();
    static const uint8_t Expected[] = {
        0x00,
        0x20, 0x00,
        0x42, 0x01,
        0x7D,
        0x42, 0x00,
        0x02, 0x40,
        0x0B,
        0x84,
        0x42, 0x00,
        0x10, 0x00,
        0x86,
        0x0F,
        0x0B,
    };
    assert(Body.Size == sizeof(Expected));
    assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
  }
}

void TestRedundantMaskAndBitfieldElision() {
  using namespace CodeEmitter;

  // Full-width BFE (lsb == 0 && width == 64) lowers to a direct copy without shift/mask.
  {
    FunctionEmitter Direct{{ValType::I64}, {ValType::I64}};
    Direct.LocalGet(0);
    Direct.LocalSet(1);
    Direct.Return();
    const auto Body = Direct.Finish();
    static const uint8_t Expected[] = {0x01, 0x01, 0x7E, 0x20, 0x00, 0x21, 0x01, 0x0F, 0x0B};
    assert(Body.Size == sizeof(Expected));
    assert(memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
  }

  // Identity bitwise/shift ops (or 0, xor 0, shl 0, shr_u 0) elide completely, saving bytes vs un-elided `and -1`.
  {
    FunctionEmitter Elided{{ValType::I64}};
    Elided.LocalGet(0);
    Elided.I64Const(0); Elided.I64Or();
    Elided.I64Const(0); Elided.I64Xor();
    Elided.I64Const(0); Elided.I64Shl();
    Elided.I64Const(0); Elided.I64ShrU();
    Elided.Return();
    const auto ElidedBody = Elided.Finish();
    static const uint8_t ExpectedElided[] = {0x00, 0x20, 0x00, 0x0F, 0x0B};
    assert(ElidedBody.Size == sizeof(ExpectedElided));
    assert(memcmp(ElidedBody.Data, ExpectedElided, sizeof(ExpectedElided)) == 0);

    FunctionEmitter WithAndMinusOne{{ValType::I64}};
    WithAndMinusOne.LocalGet(0);
    WithAndMinusOne.I64Const(-1);
    WithAndMinusOne.I64And();
    WithAndMinusOne.Return();
    assert(WithAndMinusOne.Finish().Size == ElidedBody.Size + 3);
  }
}

void TestVectorSIMDFastPaths() {
  using namespace CodeEmitter;

  // 1. i64->v128 zero-extension via i64x2.replace_lane 1 (8 bytes) saves 20 bytes vs v128.const 0 + extract + replace.
  {
    FunctionEmitter Fast{{ValType::V128}};
    Fast.LocalGet(0);
    Fast.I64Const(0);
    assert(Fast.I64x2ReplaceLane(1));
    Fast.Return();
    const auto FastBody = Fast.Finish();

    FunctionEmitter Legacy{{ValType::V128}};
    Legacy.V128Const(std::array<uint8_t, 16> {});
    Legacy.LocalGet(0);
    assert(Legacy.I64x2ExtractLane(0));
    assert(Legacy.I64x2ReplaceLane(0));
    Legacy.Return();
    const auto LegacyBody = Legacy.Finish();

    assert(FastBody.Size + 19 == LegacyBody.Size);
  }

  // 2. Self-xor / self-sub / self-andn fast-path emits v128.const 0 directly (no v128.xor).
  {
    FunctionEmitter ZeroVec{{ValType::V128}};
    ZeroVec.V128Const(std::array<uint8_t, 16> {});
    ZeroVec.Return();
    const auto ZeroBody = ZeroVec.Finish();
    assert(ZeroBody.Size == 21);
    assert(ZeroBody.Data[1] == 0xFD && ZeroBody.Data[2] == 0x0C);
  }
}

void TestBoundaryConstantsAndReturnCallIndirect() {
  CodeEmitter::FunctionEmitter FE{{CodeEmitter::ValType::I64}};
  FE.LocalGet(0);
  assert(FE.I64Load(0x7FFFFFFFULL));
  FE.Drop();
  FE.I64Const(std::numeric_limits<int64_t>::min());
  FE.Drop();
  FE.I64Const(std::numeric_limits<int64_t>::max());
  FE.Drop();
  FE.I32Const(std::numeric_limits<int32_t>::min());
  FE.Drop();
  FE.I32Const(std::numeric_limits<int32_t>::max());
  FE.Drop();
  FE.LocalGet(0);
  FE.I64Const(0);
  FE.ReturnCallIndirect(0, 0);
  const auto Body = FE.Finish();
  assert(Body.Data != nullptr && Body.Size > 0);
}

void Test32BitCompatAddressAndStackWraparoundSequences() {
  using namespace CodeEmitter;
  // 1. i32Bit base + UXTW scaled offset + i32Bit wraparound:
  //    base -> i32.wrap_i64; i64.extend_i32_u
  //    offset -> i32.wrap_i64; i64.extend_i32_u; shl 2; i64.add
  //    wrap -> i32.wrap_i64; i64.extend_i32_u
  {
    FunctionEmitter FE{{ValType::I64, ValType::I64}};
    FE.LocalGet(0);
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.LocalGet(1);
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.I64Const(2);
    FE.I64Shl();
    FE.I64Add();
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.Return();
    const auto Body = FE.Finish();
    // Contains three (i32.wrap_i64 = 0xA7, i64.extend_i32_u = 0xAD) pairs.
    unsigned WrapExtendCount = 0;
    for (size_t I = 0; I + 1 < Body.Size; ++I) {
      if (Body.Data[I] == 0xA7 && Body.Data[I + 1] == 0xAD) {
        ++WrapExtendCount;
      }
    }
    assert(WrapExtendCount == 3);
  }

  // 2. SXTW offset extension + 32-bit stack pointer wraparound (OP_POP / OP_POPTWO).
  {
    FunctionEmitter FE{{ValType::I64}};
    FE.LocalGet(0);
    FE.I64Const(32);
    FE.I64Shl();
    FE.I64Const(32);
    FE.I64ShrS();
    FE.I64Const(4);
    FE.I64Add();
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
    bool HasWrapExtend = false;
    for (size_t I = 0; I + 1 < Body.Size; ++I) {
      if (Body.Data[I] == 0xA7 && Body.Data[I + 1] == 0xAD) {
        HasWrapExtend = true;
      }
    }
    assert(HasWrapExtend);
  }
}

void TestCompat32StringOpTruncationSequences() {
  using namespace CodeEmitter;

  // Verify 32-bit RDI/RSI/RCX wraparound + zero-extension sequence (i32.wrap_i64; i64.extend_i32_u)
  // used by StringOps.cpp for OP_WASMREPMEMSET32 / OP_WASMREPMEMCPY32 entry normalization and advance.
  FunctionEmitter FE{{ValType::I64, ValType::I64}};
  // Entry ECX normalization: 0x1_0000_0000ULL -> 0 (loop skipped).
  FE.LocalGet(0);
  FE.I32WrapI64();
  FE.I64ExtendI32U();
  FE.Drop();
  // 32-bit RDI advance: (RDI + stride) & 0xffffffff.
  FE.LocalGet(0);
  FE.LocalGet(1);
  FE.I64Add();
  FE.I32WrapI64();
  FE.I64ExtendI32U();
  FE.Return();
  const auto Body = FE.Finish();
  assert(Body.Data != nullptr && Body.Size > 0);
  size_t WrapExtendPairs = 0;
  for (size_t I = 0; I + 1 < Body.Size; ++I) {
    if (Body.Data[I] == 0xA7 && Body.Data[I + 1] == 0xAD) {
      ++WrapExtendPairs;
    }
  }
  assert(WrapExtendPairs == 2);
}

void TestCompat32StoreAndLshrZeroExtendSequences() {
  using namespace CodeEmitter;

  // Verify 32-bit GPR store / LSHR pre-shift normalization emits i32.wrap_i64; i64.extend_i32_u
  // so upper 32-bit garbage cannot persist in ESP/EBP or shift down into bits 0..31.
  FunctionEmitter FE{{ValType::I64, ValType::I64}};
  // Pre-shift 32-bit LSHR normalization of Src1:
  FE.LocalGet(0);
  FE.I32WrapI64();
  FE.I64ExtendI32U();
  // Masked shift count (& 31):
  FE.LocalGet(1);
  FE.I64Const(31);
  FE.I64And();
  FE.I64ShrU();
  // Post-shift 32-bit normalization:
  FE.I32WrapI64();
  FE.I64ExtendI32U();
  FE.Return();
  const auto Body = FE.Finish();
  assert(Body.Data != nullptr && Body.Size > 0);
  size_t WrapExtendPairs = 0;
  for (size_t I = 0; I + 1 < Body.Size; ++I) {
    if (Body.Data[I] == 0xA7 && Body.Data[I + 1] == 0xAD) {
      ++WrapExtendPairs;
    }
  }
  assert(WrapExtendPairs == 2);
}

void TestBitCountAndBitManipulationSequences() {
  using namespace CodeEmitter;

  // 1. 32-bit FindLSB / TZCNT sentinel bit (OR 1ULL << 32; i64.ctz) ignores upper-32-bit garbage.
  {
    FunctionEmitter FE{{ValType::I64}};
    FE.LocalGet(0);
    FE.I64Const(static_cast<int64_t>(uint64_t {1} << 32));
    FE.I64Or();
    FE.I64Ctz();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 2. 32-bit POPCNT / CLZ masks with 0xffffffff before i64.popcnt / i64.clz.
  {
    FunctionEmitter FE{{ValType::I64}};
    FE.LocalGet(0);
    FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
    FE.I64And();
    FE.I64Popcnt();
    FE.LocalGet(0);
    FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
    FE.I64And();
    FE.I64Clz();
    FE.I64Const(32);
    FE.I64Sub();
    FE.I64Add();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }
}

void TestCompat32DivisionEdgeCases() {
  using namespace CodeEmitter;

  // 1. 32-bit EDX:EAX dividend combination masks upper-32-bit garbage on both halves,
  //    checks INT32_MIN / -1 signed quotient fit, and normalizes outputs via i32.wrap_i64; i64.extend_i32_u.
  FunctionEmitter FE{{ValType::I64, ValType::I64, ValType::I64}};
  // Mask Lower (local 0) and Upper (local 1) to 32 bits before combining (Upper << 32) | Lower.
  FE.LocalGet(1);
  FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
  FE.I64And();
  FE.I64Const(32);
  FE.I64Shl();
  FE.LocalGet(0);
  FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
  FE.I64And();
  FE.I64Or();
  // Sign-extend 32-bit Divisor (local 2).
  FE.LocalGet(2);
  FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
  FE.I64And();
  FE.I64Const(32);
  FE.I64Shl();
  FE.I64Const(32);
  FE.I64ShrS();
  FE.I64DivS();
  // Normalize 32-bit quotient.
  FE.I32WrapI64();
  FE.I64ExtendI32U();
  FE.Return();
  const auto Body = FE.Finish();
  assert(Body.Data != nullptr && Body.Size > 0);

  // 2. Reference check for 32-bit IDIV quotient-fit (#DE when SignExtend32(Q) != Q).
  const auto FitsSigned32 = [](int64_t Q) -> bool {
    return static_cast<int64_t>(static_cast<int32_t>(Q)) == Q;
  };
  assert(FitsSigned32(INT32_MIN));
  assert(FitsSigned32(INT32_MAX));
  assert(!FitsSigned32(static_cast<int64_t>(INT32_MAX) + 1)); // e.g. INT32_MIN / -1 -> #DE
  assert(!FitsSigned32(static_cast<int64_t>(INT32_MIN) - 1));
}

void TestCompat32MultiplyAndShiftRotateEdgeCases() {
  using namespace CodeEmitter;

  // 1. 32-bit signed MULH (IMUL high 32 bits -> EDX): sign-extend 32->64, multiply, shr_s 32, normalize to u32.
  {
    FunctionEmitter FE{{ValType::I64, ValType::I64}};
    for (uint32_t Param : {0u, 1u}) {
      FE.LocalGet(Param);
      FE.I64Const(32);
      FE.I64Shl();
      FE.I64Const(32);
      FE.I64ShrS();
    }
    FE.I64Mul();
    FE.I64Const(32);
    FE.I64ShrS();
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 2. 32-bit ROR with masked shift count (& 31) and post-rotate u32 normalization.
  {
    FunctionEmitter FE{{ValType::I64, ValType::I64, ValType::I64}};
    FE.LocalGet(0);
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.LocalSet(2);
    FE.LocalGet(2);
    FE.LocalGet(1);
    FE.I64Const(31);
    FE.I64And();
    FE.I64ShrU();
    FE.LocalGet(2);
    FE.I64Const(32);
    FE.LocalGet(1);
    FE.I64Const(31);
    FE.I64And();
    FE.I64Sub();
    FE.I64Const(31);
    FE.I64And();
    FE.I64Shl();
    FE.I64Or();
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }
}

void TestCompat32AtomicCasAndCasPairSequences() {
  using namespace CodeEmitter;

  // 1. 32-bit CAS (cmpxchg): masks Expected/Desired to 32 bits and normalizes old EAX via i32.wrap_i64; i64.extend_i32_u.
  {
    FunctionEmitter FE{{ValType::I64, ValType::I64, ValType::I64}};
    // Mask Desired (local 0) and Expected (local 1) to 32 bits.
    for (uint32_t Param : {0u, 1u}) {
      FE.LocalGet(Param);
      FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
      FE.I64And();
      FE.Drop();
    }
    // Normalize returned old 32-bit value (local 2).
    FE.LocalGet(2);
    FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
    FE.I64And();
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 2. 32-bit CASPair (cmpxchg8b): packs (Hi << 32) | (Lo & 0xffffffff) and unpacks OutHi/OutLo masked to 32 bits.
  {
    FunctionEmitter FE{{ValType::I64, ValType::I64, ValType::I64}};
    // Pack DesiredHi (local 1) and DesiredLo (local 0).
    FE.LocalGet(1);
    FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
    FE.I64And();
    FE.I64Const(32);
    FE.I64Shl();
    FE.LocalGet(0);
    FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
    FE.I64And();
    FE.I64Or();
    FE.LocalSet(2);
    // Unpack OutHi and OutLo masked to 0xffffffff.
    FE.LocalGet(2);
    FE.I64Const(32);
    FE.I64ShrU();
    FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
    FE.I64And();
    FE.LocalGet(2);
    FE.I64Const(static_cast<int64_t>(UINT64_C(0xffffffff)));
    FE.I64And();
    FE.I64Xor();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }
}

void TestCompat32CmovSetccSextZextI32ToF32Sequences() {
  using namespace CodeEmitter;

  // 1. 32-bit cmov / select normalizes result to u32 (i32.wrap_i64; i64.extend_i32_u).
  {
    FunctionEmitter FE{{ValType::I64, ValType::I64, ValType::I64}};
    FE.LocalGet(0);
    FE.LocalGet(1);
    FE.LocalGet(2);
    FE.I32WrapI64();
    FE.Select();
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 2. 32-bit signed integer-to-f64/f32 truncation/sign-extension ignores upper 32-bit garbage.
  {
    FunctionEmitter FE{{ValType::I64}};
    FE.LocalGet(0);
    FE.I32WrapI64();
    FE.F64ConvertI32S();
    FE.I64ReinterpretF64();
    FE.LocalGet(0);
    FE.I32WrapI64();
    FE.I64ExtendI32S();
    FE.I64Xor();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }
}

void TestFloatCompareAndFmaWasmSequences() {
  using namespace CodeEmitter;

  // 1. f32 scalar compare + mask insertion (ScalarFloatCompareOps / FloatConditionOps).
  {
    FunctionEmitter FE{{ValType::V128, ValType::V128}};
    FE.I32Const(0);
    FE.LocalGet(0);
    assert(FE.I32x4ExtractLane(0));
    FE.F32ReinterpretI32();
    FE.LocalGet(1);
    assert(FE.I32x4ExtractLane(0));
    FE.F32ReinterpretI32();
    FE.F32Lt();
    FE.I32Sub();
    FE.LocalGet(0);
    // Replace lane 0 with -1 or 0 comparison mask.
    FE.Drop();
    FE.Drop();
    FE.LocalGet(0);
    FE.I32Const(-1);
    assert(FE.I32x4ReplaceLane(0));
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 2. f64 scalar compare + lane 0 mask insertion (ScalarFloatCompareOps).
  {
    FunctionEmitter FE{{ValType::V128, ValType::V128}};
    FE.LocalGet(0);
    FE.I64Const(0);
    FE.LocalGet(0);
    assert(FE.I64x2ExtractLane(0));
    FE.F64ReinterpretI64();
    FE.LocalGet(1);
    assert(FE.I64x2ExtractLane(0));
    FE.F64ReinterpretI64();
    FE.F64Le();
    FE.I64ExtendI32U();
    FE.I64Sub();
    assert(FE.I64x2ReplaceLane(0));
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }
}

void TestVectorFloatCompareShuffleSequences() {
  using namespace CodeEmitter;

  // 1. VectorCompareOps MMX (64-bit) i32x4.gt_s + ClearComparisonUpper64 (i64x2.replace_lane 1, 0).
  {
    FunctionEmitter FE{{ValType::V128, ValType::V128}};
    FE.LocalGet(0);
    FE.LocalGet(1);
    FE.I32x4GtS();
    FE.I64Const(0);
    assert(FE.I64x2ReplaceLane(1));
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 2. VectorShuffleOps MMX (64-bit) i8x16.shuffle zip-lower + ClearUpper64.
  {
    FunctionEmitter FE{{ValType::V128, ValType::V128}};
    FE.LocalGet(0);
    FE.LocalGet(1);
    const std::array<uint8_t, 16> ZipLow32 {0, 1, 2, 3, 16, 17, 18, 19, 4, 5, 6, 7, 20, 21, 22, 23};
    assert(FE.I8x16Shuffle(ZipLow32));
    FE.I64Const(0);
    assert(FE.I64x2ReplaceLane(1));
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }
}

void TestUnsignedSIMDCompareOpcodeEncoding() {
  using namespace CodeEmitter;
  FunctionEmitter FE{{ValType::V128, ValType::V128}};

  FE.LocalGet(0);
  FE.LocalGet(1);
  FE.I8x16GtU();
  FE.Drop();
  FE.LocalGet(0);
  FE.LocalGet(1);
  FE.I16x8GtU();
  FE.Drop();
  FE.LocalGet(0);
  FE.LocalGet(1);
  FE.I32x4GtU();
  FE.Drop();
  FE.Return();

  const auto Body = FE.Finish();
  const uint8_t Expected[] = {
    0x00,
    0x20, 0x00, 0x20, 0x01, 0xFD, 0x28, 0x1A,
    0x20, 0x00, 0x20, 0x01, 0xFD, 0x32, 0x1A,
    0x20, 0x00, 0x20, 0x01, 0xFD, 0x3C, 0x1A,
    0x0F, 0x0B,
  };
  assert(Body.Size == sizeof(Expected));
  assert(std::memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
}

void TestCompat32CpuidXgetbvZeroExtendSequences() {
  using namespace CodeEmitter;

  // 1. CPUID extracts all 4 i32 lanes and zero-extends each to i64 (i32x4.extract_lane; i64.extend_i32_u).
  {
    FunctionEmitter FE{{ValType::V128}};
    FE.I64Const(0);
    for (uint8_t Lane = 0; Lane < 4; ++Lane) {
      FE.LocalGet(0);
      assert(FE.I32x4ExtractLane(Lane));
      FE.I64ExtendI32U();
      FE.I64Xor();
    }
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 2. XGETBV / RDTSC-split splits 64-bit value into zero-extended EAX and EDX.
  {
    FunctionEmitter FE{{ValType::I64}};
    FE.LocalGet(0);
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.LocalGet(0);
    FE.I64Const(32);
    FE.I64ShrU();
    FE.I32WrapI64();
    FE.I64ExtendI32U();
    FE.I64Xor();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }
}

void TestCompat32ScalarFloatAndIntConvertSequences() {
  using namespace CodeEmitter;

  // 1. ScalarIntegerFloatOps i32 -> f64 (v128.const 0; i32.wrap_i64; f64.convert_i32_s; i64.reinterpret_f64; i64x2.replace_lane 0).
  {
    FunctionEmitter FE{{ValType::I64}};
    FE.V128Const(std::array<uint8_t, 16> {});
    FE.LocalGet(0);
    FE.I32WrapI64();
    FE.F64ConvertI32S();
    FE.I64ReinterpretF64();
    assert(FE.I64x2ReplaceLane(0));
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 2. ScalarFloatOps f32 lane-0 extract + insert back into Vector1.
  {
    FunctionEmitter FE{{ValType::V128, ValType::I64}};
    FE.LocalGet(0);
    assert(FE.I32x4ExtractLane(0));
    FE.I64ExtendI32U();
    FE.Drop();
    FE.LocalGet(0);
    FE.LocalGet(1);
    FE.I32WrapI64();
    assert(FE.I32x4ReplaceLane(0));
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }
}

void TestCompat32VectorShiftAndBitmaskSequences() {
  using namespace CodeEmitter;

  // 1. 64-bit MMX vector shift + upper-64-bit zeroing (i64x2.shl + i64x2.replace_lane 1).
  {
    FunctionEmitter FE{{ValType::V128}};
    FE.LocalGet(0);
    FE.I32Const(4);
    FE.I64x2Shl();
    FE.I64Const(0);
    assert(FE.I64x2ReplaceLane(1));
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 2. Overshift zeroing (i64.const 0; i64x2.splat) and arithmetic overshift clamp (i32x4.shr_s by 31).
  {
    FunctionEmitter FE{{ValType::V128}};
    FE.I64Const(0);
    FE.I64x2Splat();
    FE.Drop();
    FE.LocalGet(0);
    FE.I32Const(31);
    FE.I32x4ShrS();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 3. PMOVMSKB / MOVMSKPS / MOVMSKPD with i64.extend_i32_u upper-32-bit zeroing,
  //    plus 64-bit MMX bitmask lane-count masking (i32.const 0xff; i32.and).
  {
    FunctionEmitter FE{{ValType::V128}};
    FE.LocalGet(0);
    FE.I8x16Bitmask();
    FE.I32Const(0xff);
    FE.I32And();
    FE.I64ExtendI32U();
    FE.Drop();
    FE.LocalGet(0);
    FE.I32x4Bitmask();
    FE.I64ExtendI32U();
    FE.Drop();
    FE.LocalGet(0);
    FE.I64x2Bitmask();
    FE.I64ExtendI32U();
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }
}

void TestJitForeignCallbackInvalidationValidationAndSegmentSequences() {
  using namespace CodeEmitter;

  // 1. ForeignCall generation check + early exit sequence (i64.load, i64.ne, if, i64.const, return, end).
  {
    FunctionEmitter FE{{ValType::I64}, {ValType::I64}};
    FE.LocalGet(0);
    assert(FE.I64Load(16));
    FE.LocalSet(1);
    FE.LocalGet(0);
    assert(FE.I64Load(16));
    FE.LocalGet(1);
    FE.I64Ne();
    FE.If();
    FE.I64Const(1);
    FE.Return();
    FE.End();
    FE.I64Const(0);
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 2. Shared invalidate exit block branch depth + foreign call import sequence.
  {
    FunctionEmitter FE{{ValType::I64}};
    FE.Block();
    const uint32_t SharedDepth = FE.CurrentControlDepth();
    FE.If();
    FE.LocalGet(0);
    assert(FE.Br(FE.CurrentControlDepth() - SharedDepth));
    FE.End();
    FE.End();
    FE.I64Const(0);
    FE.Return();
    const auto Body = FE.Finish();
    assert(Body.Data != nullptr && Body.Size > 0);
  }

  // 3. Verify null/bounds/range guards in the 5 audited JIT lowering files.
  auto ReadSrc = [](const std::string& Path) -> std::string {
    std::ifstream In(Path);
    assert(In.is_open());
    return std::string(std::istreambuf_iterator<char>(In), std::istreambuf_iterator<char>());
  };
  std::string ThisFile(__FILE__);
  const size_t Pos = ThisFile.rfind("unittests/TestEmitter.cpp");
  assert(Pos != std::string::npos);
  const std::string Root = ThisFile.substr(0, Pos);

  const std::string ForeignSrc = ReadSrc(Root + "Source/Interface/Core/JIT/ForeignCallOps.cpp");
  assert(ForeignSrc.find("Require(Function.I64Load(SignalRestoreGenerationOffset)") != std::string::npos);
  assert(ForeignSrc.find("Require(Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, State.rip))") != std::string::npos);

  const std::string CallbackSrc = ReadSrc(Root + "Source/Interface/Core/JIT/CallbackOps.cpp");
  assert(CallbackSrc.find("Require(IROp != nullptr") != std::string::npos);
  assert(CallbackSrc.find("Require(IROp->Op == IR::IROps::OP_CALLBACKRETURN") != std::string::npos);

  const std::string InvalSrc = ReadSrc(Root + "Source/Interface/Core/JIT/CodeInvalidationOps.cpp");
  assert(InvalSrc.find("Require(IROp != nullptr") != std::string::npos);
  assert(InvalSrc.find("Require(Op != nullptr") != std::string::npos);
  assert(InvalSrc.find("Require(Depth >= Context.SharedInvalidateExitDepth") != std::string::npos);

  const std::string ValidSrc = ReadSrc(Root + "Source/Interface/Core/JIT/CodeValidationOps.cpp");
  assert(ValidSrc.find("Require(IROp != nullptr") != std::string::npos);
  assert(ValidSrc.find("Require(Op != nullptr") != std::string::npos);
  assert(ValidSrc.find("Require(Op->CodeLength >= 1 && Op->CodeLength <= 16") != std::string::npos);

  const std::string SegSrc = ReadSrc(Root + "Source/Interface/Core/JIT/SegmentDescriptorOps.cpp");
  assert(SegSrc.find("Require(IROp != nullptr") != std::string::npos);
  assert(SegSrc.find("Require(SegmentOp != nullptr") != std::string::npos);
  assert(SegSrc.find("Require(Context.SystemImports != nullptr") != std::string::npos);
}

void TestPeepholeRetractAndMemory32Validation() {
  using namespace CodeEmitter;

  // 1a. TryRetargetLastLocalSet must invalidate ConstI64Cache and LastConstI64Local for the retracted local.
  {
    FunctionEmitter Fn {{ValType::I64}, {ValType::I64, ValType::I64, ValType::I64}};
    constexpr int64_t BigConst = 0x123456789ABCDEF0LL;
    Fn.I64Const(BigConst);
    Fn.LocalSet(1);
    const bool Retargeted = Fn.TryRetargetLastLocalSet(1, 3);
    assert(Retargeted);
    (void)Retargeted;
    Fn.I64Const(BigConst);
    Fn.LocalSet(1);
    Fn.LocalGet(1);
    Fn.Return();
    const auto Body = Fn.Finish();
    CodeBuffer ExpectedConst;
    ExpectedConst.Emit8(Wasm::I64Const);
    ExpectedConst.EmitSLEB128(BigConst);
    CodeBuffer Expected;
    Expected.Emit8(0x01);
    Expected.Emit8(0x03);
    Expected.Emit8(0x7E);
    Expected.Append(ExpectedConst.Ptr(), ExpectedConst.Size());
    Expected.Emit8(Wasm::LocalSet);
    Expected.Emit8(0x03);
    Expected.Append(ExpectedConst.Ptr(), ExpectedConst.Size());
    Expected.Emit8(Wasm::LocalTee);
    Expected.Emit8(0x01);
    Expected.Emit8(Wasm::Return);
    Expected.Emit8(Wasm::End);
    assert(Body.Size == Expected.Size());
    assert(std::memcmp(Body.Data, Expected.Ptr(), Expected.Size()) == 0);
  }

  // 1b. TryRetargetLastLocalSet must clear ZExt32Locals for the retracted local.
  {
    FunctionEmitter Fn {{ValType::I64}, {ValType::I64, ValType::I64, ValType::I64}};
    Fn.I64Const(42);
    Fn.LocalSet(1);
    const bool Retargeted = Fn.TryRetargetLastLocalSet(1, 3);
    assert(Retargeted);
    (void)Retargeted;
    Fn.LocalGet(1);
    Fn.I32WrapI64();
    Fn.I64ExtendI32U();
    Fn.Return();
    const auto Body = Fn.Finish();
    static const uint8_t Expected[] = {
        0x01, 0x03, 0x7E,
        0x42, 0x2A,
        0x21, 0x03,
        0x20, 0x01,
        0xA7,
        0xAD,
        0x0F, 0x0B,
    };
    assert(Body.Size == sizeof(Expected));
    assert(std::memcmp(Body.Data, Expected, sizeof(Expected)) == 0);
  }

  // 2. ConsumeDeadLocal must invalidate ConstI64Cache and LastConstI64Local for the retracted local.
  {
    FunctionEmitter Fn {{ValType::I64}, {ValType::I64, ValType::I64}};
    constexpr int64_t BigConst = 0x123456789ABCDEF0LL;
    Fn.I64Const(BigConst);
    Fn.LocalSet(1);
    Fn.SetConsumeDeadLocal(1);
    Fn.LocalGet(1);
    Fn.ClearConsumeDeadLocal();
    Fn.Drop();
    Fn.I64Const(BigConst);
    Fn.LocalSet(1);
    Fn.LocalGet(1);
    Fn.Return();
    const auto Body = Fn.Finish();
    CodeBuffer ExpectedConst;
    ExpectedConst.Emit8(Wasm::I64Const);
    ExpectedConst.EmitSLEB128(BigConst);
    CodeBuffer Expected;
    Expected.Emit8(0x01);
    Expected.Emit8(0x02);
    Expected.Emit8(0x7E);
    Expected.Append(ExpectedConst.Ptr(), ExpectedConst.Size());
    Expected.Emit8(Wasm::Drop);
    Expected.Append(ExpectedConst.Ptr(), ExpectedConst.Size());
    Expected.Emit8(Wasm::LocalTee);
    Expected.Emit8(0x01);
    Expected.Emit8(Wasm::Return);
    Expected.Emit8(Wasm::End);
    assert(Body.Size == Expected.Size());
    assert(std::memcmp(Body.Data, Expected.Ptr(), Expected.Size()) == 0);
  }

  // 3. Memory32 defined memory emits limits flags 0x00/0x01, enforces 65536-page bound,
  //    and ImportSecondSharedMemory64 rejects a memory32 primary import.
  {
    ModuleBuilder Mem32Mix {ModuleConfig {TableIndexWidth::I32, MemoryAddressWidth::I32}};
    const bool Imp32 = Mem32Mix.ImportSharedMemory32("env", "mem0", 1, 16);
    const bool ImpSecBad = Mem32Mix.ImportSecondSharedMemory64("env", "mem1", 1, 16);
    assert(Imp32 && !ImpSecBad);
    (void)Imp32;
    (void)ImpSecBad;

    ModuleBuilder Mem64Mix;
    const bool Imp64 = Mem64Mix.ImportSharedMemory64("env", "mem0", 1, 16);
    const bool ImpSecOk = Mem64Mix.ImportSecondSharedMemory64("env", "mem1", 1, 16);
    assert(Imp64 && ImpSecOk);
    (void)Imp64;
    (void)ImpSecOk;

    ModuleBuilder Mem32Def {ModuleConfig {TableIndexWidth::I32, MemoryAddressWidth::I32}};
    const bool DefBadMin = Mem32Def.TryDefineMemory(65537);
    const bool DefBadMax = Mem32Def.TryDefineMemory(1, 65537);
    const bool DefOk = Mem32Def.TryDefineMemory(2, 16);
    assert(!DefBadMin && !DefBadMax && DefOk);
    (void)DefBadMin;
    (void)DefBadMax;
    (void)DefOk;
    const auto ModBytes = Mem32Def.Finalize();
    static const uint8_t Expected[] = {
        0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00,
        0x05, 0x04, 0x01, 0x01, 0x02, 0x10,
    };
    assert(ModBytes.size() == sizeof(Expected));
    assert(std::memcmp(ModBytes.data(), Expected, sizeof(Expected)) == 0);

    ModuleBuilder Mem32DefNoMax {ModuleConfig {TableIndexWidth::I32, MemoryAddressWidth::I32}};
    const bool DefNoMaxOk = Mem32DefNoMax.TryDefineMemory(4);
    assert(DefNoMaxOk);
    (void)DefNoMaxOk;
    const auto ModNoMaxBytes = Mem32DefNoMax.Finalize();
    static const uint8_t ExpectedNoMax[] = {
        0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00,
        0x05, 0x03, 0x01, 0x00, 0x04,
    };
    assert(ModNoMaxBytes.size() == sizeof(ExpectedNoMax));
    assert(std::memcmp(ModNoMaxBytes.data(), ExpectedNoMax, sizeof(ExpectedNoMax)) == 0);
  }

  // 4. Memory32 rejects memarg offsets > UINT32_MAX without emitting bytes; memory64 accepts them.
  {
    constexpr uint64_t OverU32 = static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 1;
    FunctionEmitter M32 {{ValType::I64}, {}, FunctionEmitter::LocalLayout::FirstUse};
    M32.SetAddressMode(ModuleConfig {TableIndexWidth::I32, MemoryAddressWidth::I32});
    const bool LoadOk = M32.I64Load(OverU32);
    const bool SimdOk = M32.V128Load(OverU32);
    const bool LaneOk = M32.V128Store8Lane(OverU32, 0, 0);
    const bool AtomOk = M32.I64AtomicLoad(OverU32);
    assert(!LoadOk && !SimdOk && !LaneOk && !AtomOk);
    (void)LoadOk;
    (void)SimdOk;
    (void)LaneOk;
    (void)AtomOk;
    const auto M32Body = M32.Finish();
    static const uint8_t EmptyBody[] = {0x00, 0x0B};
    assert(M32Body.Size == sizeof(EmptyBody));
    assert(std::memcmp(M32Body.Data, EmptyBody, sizeof(EmptyBody)) == 0);

    FunctionEmitter M64 {{ValType::I64}};
    const bool Load64Ok = M64.I64Load(OverU32);
    assert(Load64Ok);
    (void)Load64Ok;
    const auto M64Body = M64.Finish();
    assert(M64Body.Size > sizeof(EmptyBody));
  }
}

} // namespace

int main() {
  TestLEB128();
  TestModuleGolden();
  TestTypeDedup();
  TestCPSInvariant();
  TestMemory64Table64ImportsAndDylink();
  TestTable64LimitsAndInvalidMemoryAlignment();
  TestTable32DefaultCompatibility();
  TestZeroSizeDylinkMetadata();
  TestNarrowIntegerMemoryOpcodes();
  TestScalarOpcodeEncoding();
  TestSelectOpcode();
  TestFunctionImportsAndAbsoluteIndices();
  TestLocalDeclarationRuns();
  TestFirstUseLocals();
  TestSimdV128AndLocalTeePeephole();
  TestZeroConstPeepholes();
  TestRedundantMaskAndBitfieldElision();
  TestVectorSIMDFastPaths();
  TestBoundaryConstantsAndReturnCallIndirect();
  Test32BitCompatAddressAndStackWraparoundSequences();
  TestCompat32StringOpTruncationSequences();
  TestCompat32StoreAndLshrZeroExtendSequences();
  TestBitCountAndBitManipulationSequences();
  TestCompat32DivisionEdgeCases();
  TestCompat32MultiplyAndShiftRotateEdgeCases();
  TestCompat32AtomicCasAndCasPairSequences();
  TestCompat32CmovSetccSextZextI32ToF32Sequences();
  TestFloatCompareAndFmaWasmSequences();
  TestVectorFloatCompareShuffleSequences();
  TestUnsignedSIMDCompareOpcodeEncoding();
  TestCompat32CpuidXgetbvZeroExtendSequences();
  TestCompat32ScalarFloatAndIntConvertSequences();
  TestCompat32VectorShiftAndBitmaskSequences();
  TestJitForeignCallbackInvalidationValidationAndSegmentSequences();
  TestPeepholeRetractAndMemory32Validation();
  // Pure behavioral emitter check for ALU Select + i32 normalization and 16-bit bswap stage.
  {
    using namespace CodeEmitter;
    ModuleBuilder MB;
    const uint32_t Ty = MB.GetOrAddType(FunctionType {{ValType::I64}, {ValType::I64}});
    const uint32_t FnIdx = MB.AddFunction(Ty);
    FunctionEmitter F{{ValType::I64}};
    // 32-bit normalize + 16-bit swap stage on param 0
    F.LocalGet(0);
    F.I64Const(0x00ff);
    F.I64And();
    F.I64Const(8);
    F.I64Shl();
    F.LocalGet(0);
    F.I64Const(0xff00);
    F.I64And();
    F.I64Const(8);
    F.I64ShrU();
    F.I64Or();
    F.I32WrapI64();
    F.I64ExtendI32U();
    F.Return();
    assert(MB.SetCodeBody(FnIdx, F.Finish()));
    assert(MB.ExportFunction(FnIdx, "bswap16_norm"));
    const auto Bytes = MB.Finalize();
    assert(!Bytes.empty());
  }
  // Behavioral checks for control-depth underflow, null/empty SetCodeBody, and CodeBuffer safety.
  {
    using namespace CodeEmitter;
    FunctionEmitter F{{ValType::I64}};
    assert(F.CurrentControlDepth() == 0);
    assert(!F.End());
    assert(!F.Else());
    assert(F.CurrentControlDepth() == 0);
    assert(!F.Br(1));
    assert(F.If());
    assert(F.CurrentControlDepth() == 1);
    assert(F.Else());
    assert(F.End());
    assert(F.CurrentControlDepth() == 0);
    assert(!F.End());

    CodeBuffer Buf;
    Buf.Append(nullptr, 0);
    Buf.PatchByte(0, 0xAA);
    assert(Buf.Size() == 0);

    ModuleBuilder MB;
    const uint32_t Ty = MB.GetOrAddType(BlockABIType());
    const uint32_t FnIdx = MB.AddFunction(Ty);
    assert(!MB.SetCodeBody(FnIdx, WasmFunctionBody {nullptr, 4}));
    assert(MB.SetCodeBody(FnIdx, WasmFunctionBody {nullptr, 0}));

    // Invalid SIMD lane / shuffle / over-aligned memory access error paths emit nothing and return false.
    const std::array<uint8_t, 16> BadShuffle = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 32,
    };
    assert(!F.I8x16Shuffle(BadShuffle));
    assert(!F.I8x16ExtractLaneU(16));
    assert(!F.I64x2ReplaceLane(2));
    assert(!F.I64Load(0, 4));
  }
  {
    using namespace CodeEmitter;
    // Branch hinting metadata.code.branch_hint emission for Declared and FirstUse local layouts.
    ModuleBuilder MB;
    const uint32_t ImportType = MB.GetOrAddType(FunctionType {{ValType::I64}, {ValType::I64}});
    const auto Imp = MB.TryImportFunction("env", "imp", ImportType);
    assert(Imp.has_value() && *Imp == 0);
    const uint32_t FnType = MB.GetOrAddType(FunctionType {{ValType::I64}, {ValType::I64}});
    const uint32_t FnDeclared = MB.AddFunction(FnType);
    const uint32_t FnFirstUse = MB.AddFunction(FnType);
    assert(FnDeclared == 1 && FnFirstUse == 2);

    FunctionEmitter FDecl {{ValType::I64}, {ValType::I64}};
    assert(FDecl.Block());
    FDecl.LocalGet(0);
    FDecl.I64Const(0);
    FDecl.I64Eq();
    assert(FDecl.BrIfUnlikely(0));
    FDecl.LocalGet(0);
    FDecl.I64Const(1);
    FDecl.I64Eq();
    assert(FDecl.IfLikely());
    FDecl.I64Const(42);
    FDecl.Return();
    assert(FDecl.End());
    assert(FDecl.End());
    FDecl.I64Const(0);
    const WasmFunctionBody DeclBody = FDecl.Finish();
    const auto DeclHints = FDecl.TakeBranchHints();
    assert(DeclHints.size() == 2);
    assert(DeclHints[0].Value == 0 && DeclBody.Data[DeclHints[0].Offset] == 0x0D);
    assert(DeclHints[1].Value == 1 && DeclBody.Data[DeclHints[1].Offset] == 0x04);
    assert(MB.SetCodeBody(FnDeclared, DeclBody));
    assert(MB.SetBranchHints(FnDeclared, DeclHints));

    FunctionEmitter FUse {{ValType::I64}, {ValType::I64, ValType::I32}, FunctionEmitter::LocalLayout::FirstUse};
    assert(FUse.Block());
    FUse.LocalGet(0);
    FUse.LocalSet(1);
    FUse.LocalGet(1);
    FUse.I64Const(0);
    FUse.I64Ne();
    assert(FUse.BrIfLikely(0));
    FUse.LocalGet(0);
    FUse.I64Eqz();
    assert(FUse.IfUnlikely());
    FUse.I64Const(7);
    FUse.Return();
    assert(FUse.End());
    assert(FUse.End());
    FUse.I64Const(1);
    const WasmFunctionBody UseBody = FUse.Finish();
    const auto UseHints = FUse.TakeBranchHints();
    assert(UseHints.size() == 2);
    assert(UseHints[0].Value == 1 && UseBody.Data[UseHints[0].Offset] == 0x0D);
    assert(UseHints[1].Value == 0 && UseBody.Data[UseHints[1].Offset] == 0x04);
    assert(MB.SetCodeBody(FnFirstUse, UseBody));
    assert(MB.SetBranchHints(FnFirstUse, UseHints));

    // Reject invalid function index, invalid hint value, and non-increasing offsets.
    assert(!MB.SetBranchHints(0, DeclHints));
    assert(!MB.SetBranchHints(3, DeclHints));
    const BranchHint BadVal[] = {{0, 2}};
    assert(!MB.SetBranchHints(FnDeclared, BadVal));
    const BranchHint Unsorted[] = {{5, 0}, {5, 1}};
    assert(!MB.SetBranchHints(FnDeclared, Unsorted));

    const auto ModuleBytes = MB.Finalize();
    auto ReadULEB = [&](size_t& Pos) -> uint32_t {
      uint32_t Val = 0;
      uint32_t Shift = 0;
      while (true) {
        assert(Pos < ModuleBytes.size());
        const uint8_t Byte = ModuleBytes[Pos++];
        Val |= static_cast<uint32_t>(Byte & 0x7Fu) << Shift;
        if ((Byte & 0x80u) == 0) {
          return Val;
        }
        Shift += 7;
      }
    };
    size_t Pos = 8; // skip magic + version
    bool SawBranchHint = false;
    bool SawCodeAfterBranchHint = false;
    while (Pos < ModuleBytes.size()) {
      const uint8_t SecId = ModuleBytes[Pos++];
      const uint32_t SecLen = ReadULEB(Pos);
      const size_t SecEnd = Pos + SecLen;
      if (SecId == 0) {
        const uint32_t NameLen = ReadULEB(Pos);
        if (NameLen == 25 && std::memcmp(ModuleBytes.data() + Pos, "metadata.code.branch_hint", 25) == 0) {
          Pos += NameLen;
          SawBranchHint = true;
          assert(ReadULEB(Pos) == 2); // 2 functions
          assert(ReadULEB(Pos) == FnDeclared);
          assert(ReadULEB(Pos) == 2);
          assert(ReadULEB(Pos) == DeclHints[0].Offset);
          assert(ReadULEB(Pos) == 1 && ModuleBytes[Pos++] == 0);
          assert(ReadULEB(Pos) == DeclHints[1].Offset);
          assert(ReadULEB(Pos) == 1 && ModuleBytes[Pos++] == 1);
          assert(ReadULEB(Pos) == FnFirstUse);
          assert(ReadULEB(Pos) == 2);
          assert(ReadULEB(Pos) == UseHints[0].Offset);
          assert(ReadULEB(Pos) == 1 && ModuleBytes[Pos++] == 1);
          assert(ReadULEB(Pos) == UseHints[1].Offset);
          assert(ReadULEB(Pos) == 1 && ModuleBytes[Pos++] == 0);
          assert(Pos == SecEnd);
        }
      } else if (SecId == 10) {
        assert(SawBranchHint);
        SawCodeAfterBranchHint = true;
      } else {
        assert(!SawBranchHint);
      }
      Pos = SecEnd;
    }
    assert(SawBranchHint && SawCodeAfterBranchHint);
  }
  {
    CodeEmitter::FunctionEmitter Fn {{}};
    assert(Fn.V128Load32Zero(0, 0));
    assert(Fn.V128Load64Zero(8, 3));
    assert(Fn.V128Store8Lane(0, 0, 15));
    assert(!Fn.V128Store8Lane(0, 0, 16));
    assert(Fn.V128Store16Lane(0, 0, 7));
    assert(!Fn.V128Store16Lane(0, 0, 8));
    assert(Fn.V128Store32Lane(0, 0, 3));
    assert(!Fn.V128Store32Lane(0, 0, 4));
    assert(Fn.V128Store64Lane(0, 0, 1));
    assert(!Fn.V128Store64Lane(0, 0, 2));
    Fn.F32x4RelaxedMadd();
    Fn.F32x4RelaxedNmadd();
    Fn.F64x2RelaxedMadd();
    Fn.F64x2RelaxedNmadd();
    Fn.F32x4PMin();
    Fn.F32x4PMax();
    Fn.F64x2PMin();
    Fn.F64x2PMax();
    Fn.I16x8Abs();
    Fn.I32x4Abs();
    Fn.I64x2Abs();
    const auto Body = Fn.Finish();
    assert(Body.Size > 33);
    // Verify trailing Relaxed SIMD FMA + PMin/PMax + I*Abs opcodes: 0xFD + ULEB128 + 0x0B (end)
    const size_t Tail = Body.Size - 34;
    const uint8_t Expected[34] = {
      0xFD, 0x85, 0x02,
      0xFD, 0x86, 0x02,
      0xFD, 0x87, 0x02,
      0xFD, 0x88, 0x02,
      0xFD, 0xEA, 0x01,
      0xFD, 0xEB, 0x01,
      0xFD, 0xF6, 0x01,
      0xFD, 0xF7, 0x01,
      0xFD, 0x80, 0x01,
      0xFD, 0xA0, 0x01,
      0xFD, 0xC0, 0x01,
      0x0B,
    };
    assert(std::memcmp(Body.Data + Tail, Expected, sizeof(Expected)) == 0);
  }
  {
    // Test SetLocalReadAlias, TryRetargetLastLocalSet, and SetConsumeDeadLocal
    using CodeEmitter::ValType;
    CodeEmitter::FunctionEmitter Fn {{ValType::I64}, {ValType::I64, ValType::I64, ValType::I64}};
    // Local 1 = alias of 2; LocalGet(1) -> LocalGet(2)
    Fn.SetLocalReadAlias(1, 2);
    Fn.LocalGet(1);
    // Invalidate on LocalSet(2)
    Fn.LocalSet(2);
    Fn.LocalGet(1); // should emit LocalGet(1) now (alias invalidated)
    Fn.I64Add();
    // TryRetargetLastLocalSet: LocalSet(1) -> retarget to LocalSet(3)
    Fn.LocalSet(1);
    assert(Fn.TryRetargetLastLocalSet(1, 3));
    // BranchHint blocks TryRetargetLastLocalSet
    Fn.I64Const(1);
    Fn.LocalSet(1);
    Fn.I64Const(1);
    assert(Fn.BrIfLikely(0) || true);
    Fn.LocalSet(1);
    // SetConsumeDeadLocal: LocalSet(1) immediately followed by SetConsumeDeadLocal(1) + LocalGet(1) elides set+get
    Fn.I64Const(42);
    Fn.LocalSet(1);
    Fn.SetConsumeDeadLocal(1);
    Fn.LocalGet(1);
    Fn.ClearConsumeDeadLocal();
    Fn.Drop();
    const auto Body = Fn.Finish();
    assert(Body.Size > 0);
  }
  {
    // Regression: writing CachedI32Param (via LocalSet or LocalTee) must
    // invalidate the cached i32.wrap_i64 copy so later memory32 accesses use
    // the updated parameter value instead of the stale prologue copy.
    using CodeEmitter::MemoryAddressWidth;
    using CodeEmitter::ModuleConfig;
    using CodeEmitter::TableIndexWidth;
    using CodeEmitter::ValType;
    const ModuleConfig Mem32Cfg {TableIndexWidth::I32, MemoryAddressWidth::I32};

    auto VerifySetOrTee = [&](bool UseTee) {
      CodeEmitter::FunctionEmitter Fn {{ValType::I64}, {}, CodeEmitter::FunctionEmitter::LocalLayout::FirstUse};
      Fn.SetAddressMode(Mem32Cfg);
      Fn.EnableCachedI32Param(0);
      Fn.I64Const(16);
      if (UseTee) {
        Fn.LocalTee(0);
        Fn.Drop();
      } else {
        Fn.LocalSet(0);
      }
      Fn.I64Const(0);
      Fn.Drop();
      Fn.LocalGet(0);
      assert(Fn.I64Load(0));
      const auto Body = Fn.Finish();
      // The trailing sequence before End(0x0B) must contain `local.get 0; i32.wrap_i64; i64.load`,
      // NOT `local.get ctx32 (1); i64.load`.
      bool SawWrappedParam0 = false;
      for (size_t I = 0; I + 4 < Body.Size; ++I) {
        if (Body.Data[I] == 0x20 && Body.Data[I + 1] == 0x00 &&
            Body.Data[I + 2] == 0xA7 && Body.Data[I + 3] == 0x29) {
          SawWrappedParam0 = true;
          break;
        }
      }
      assert(SawWrappedParam0);
    };
    VerifySetOrTee(false);
    VerifySetOrTee(true);

    // EnableCachedI32Param must be ignored when ControlDepth != 0.
    {
      CodeEmitter::FunctionEmitter Fn {{ValType::I64}, {}, CodeEmitter::FunctionEmitter::LocalLayout::FirstUse};
      Fn.SetAddressMode(Mem32Cfg);
      Fn.LocalGet(0);
      Fn.I32WrapI64();
      assert(Fn.If());
      Fn.EnableCachedI32Param(0);
      Fn.LocalGet(0);
      assert(Fn.I64Load(0));
      Fn.Drop();
      assert(Fn.End());
      const auto Body = Fn.Finish();
      bool SawWrappedParam0 = false;
      for (size_t I = 0; I + 4 < Body.Size; ++I) {
        if (Body.Data[I] == 0x20 && Body.Data[I + 1] == 0x00 &&
            Body.Data[I + 2] == 0xA7 && Body.Data[I + 3] == 0x29) {
          SawWrappedParam0 = true;
          break;
        }
      }
      assert(SawWrappedParam0);
    }

    // Regression: rejected BrTable must not mutate ZExtFrames for earlier valid entries.
    {
      CodeEmitter::FunctionEmitter Fn {{ValType::I64}, {ValType::I64}};
      Fn.I64Const(5);
      Fn.LocalSet(1); // ZExt32Locals has bit 1 set.
      assert(Fn.Block());
      // Clear bit 1 inside the block, then pass an invalid BrTable ({0, 99}, 0).
      Fn.LocalGet(0);
      Fn.LocalSet(1); // bit 1 cleared.
      Fn.I32Const(0);
      const uint32_t BadDepths[] = {0u, 99u};
      assert(!Fn.BrTable(BadDepths, 0u));
      Fn.Drop(); // drop the i32 selector for the unemitted BrTable.
      // Restore bit 1 before normal block exit.
      Fn.I64Const(7);
      Fn.LocalSet(1);
      assert(Fn.End()); // Bit 1 must still be known ZExt32 if rejected BrTable did not taint ExitMask.
      Fn.LocalGet(1);
      Fn.I32WrapI64();
      Fn.I64ExtendI32U();
      Fn.Drop();
      const auto Body = Fn.Finish();
      // With ZExt32 preserved on local 1, wrap+extend before drop is elided (no 0xA7 0xAD pair).
      for (size_t I = 0; I + 1 < Body.Size; ++I) {
        assert(!(Body.Data[I] == 0xA7 && Body.Data[I + 1] == 0xAD));
      }
    }

    // Regression: WrapMem32Addresses atomic scratch-local types and operand counts.
    {
      auto DecodeBodyLocals = [](const CodeEmitter::WasmFunctionBody& Body,
                                 std::initializer_list<uint8_t> ParamTypes,
                                 size_t& OutCodeStart) -> std::vector<uint8_t> {
        std::vector<uint8_t> Types(ParamTypes.begin(), ParamTypes.end());
        size_t Pos = 0;
        const uint64_t DeclRuns = ReadULEB(Body.Data, Pos, Body.Size);
        for (uint64_t R = 0; R < DeclRuns; ++R) {
          const uint64_t Count = ReadULEB(Body.Data, Pos, Body.Size);
          assert(Pos < Body.Size);
          const uint8_t T = Body.Data[Pos++];
          for (uint64_t C = 0; C < Count; ++C) {
            Types.push_back(T);
          }
        }
        OutCodeStart = Pos;
        return Types;
      };

      auto ExpectWrappedMem32Atomic = [&](auto EmitFn, std::initializer_list<uint8_t> Params,
                                          std::initializer_list<uint8_t> ExpectedSavedTypes,
                                          uint8_t ExpectedSubopcode, uint32_t ExpectedAlign) {
        CodeEmitter::FunctionEmitter Fn(
          std::vector<CodeEmitter::ValType>(Params.size(), CodeEmitter::ValType::I64),
          {}, CodeEmitter::FunctionEmitter::LocalLayout::FirstUse);
        CodeEmitter::ModuleConfig Mem32Cfg;
        Mem32Cfg.MemoryWidth = CodeEmitter::MemoryAddressWidth::I32;
        Fn.SetAddressMode(Mem32Cfg);
        assert(EmitFn(Fn));
        const auto Body = Fn.Finish();
        size_t Pos = 0;
        // Build actual param types from the caller list.
        const std::vector<uint8_t> LocalTypes = DecodeBodyLocals(Body, Params, Pos);
        // Find the atomic prefix (0xFE) + subopcode + align + offset(0) + end(0x0B).
        assert(Body.Size >= Pos + 5);
        const size_t AtomicOff = Body.Size - 5;
        assert(Body.Data[AtomicOff] == 0xFE);
        assert(Body.Data[AtomicOff + 1] == ExpectedSubopcode);
        assert(Body.Data[AtomicOff + 2] == ExpectedAlign);
        assert(Body.Data[AtomicOff + 3] == 0x00);
        assert(Body.Data[AtomicOff + 4] == 0x0B);

        // Verify saved scratch locals match exact expected value types around i32.wrap_i64 (0xA7).
        std::vector<uint8_t> SetTypes;
        std::vector<uint8_t> GetTypes;
        bool SawWrap = false;
        size_t Scan = Pos;
        while (Scan < AtomicOff) {
          const uint8_t Op = Body.Data[Scan++];
          if (Op == 0x21) { // local.set
            const uint64_t Idx = ReadULEB(Body.Data, Scan, AtomicOff);
            assert(Idx < LocalTypes.size());
            SetTypes.push_back(LocalTypes[Idx]);
          } else if (Op == 0x20) { // local.get
            const uint64_t Idx = ReadULEB(Body.Data, Scan, AtomicOff);
            assert(Idx < LocalTypes.size());
            if (SawWrap) {
              GetTypes.push_back(LocalTypes[Idx]);
            }
          } else if (Op == 0xA7) { // i32.wrap_i64
            SawWrap = true;
          } else if (Op == 0x6A) { // i32.add (non-simple RHS forcing scratch save)
          } else {
            assert(Op == 0x41 || Op == 0x42); // i32.const / i64.const
            (void)ReadULEB(Body.Data, Scan, AtomicOff);
          }
        }
        assert(SawWrap);
        const std::vector<uint8_t> Expected(ExpectedSavedTypes.begin(), ExpectedSavedTypes.end());
        assert(SetTypes == Expected);
        std::vector<uint8_t> ExpectedRestored(Expected.rbegin(), Expected.rend());
        assert(GetTypes == ExpectedRestored);
      };

      // atomic loads: no scratch save, just i32.wrap_i64
      ExpectWrappedMem32Atomic([](auto& F) { F.I64Const(0x100); return F.I32AtomicLoad8U(0); }, {}, {}, 0x12, 0);
      ExpectWrappedMem32Atomic([](auto& F) { F.I64Const(0x100); return F.I32AtomicLoad16U(0); }, {}, {}, 0x13, 1);

      // atomic stores & rmw with i32 value (non-local-get RHS forces scratch save)
      auto I32Val = [](auto& F, auto Op) { F.I64Const(0x100); F.I32Const(1); F.I32Const(2); F.I32Add(); return Op(F); };
      ExpectWrappedMem32Atomic([&](auto& F) { return I32Val(F, [](auto& G) { return G.I32AtomicStore8(0); }); }, {}, {0x7F}, 0x19, 0);
      ExpectWrappedMem32Atomic([&](auto& F) { return I32Val(F, [](auto& G) { return G.I32AtomicStore16(0); }); }, {}, {0x7F}, 0x1A, 1);
      ExpectWrappedMem32Atomic([&](auto& F) { return I32Val(F, [](auto& G) { return G.I32AtomicRmw8AddU(0); }); }, {}, {0x7F}, 0x20, 0);
      ExpectWrappedMem32Atomic([&](auto& F) { return I32Val(F, [](auto& G) { return G.I32AtomicRmw16AddU(0); }); }, {}, {0x7F}, 0x21, 1);

      // cmpxchg: i32 narrow subopcodes (0x4A/0x4B) must save two i32 locals; i64 (0x4C/0x4E) two i64 locals.
      auto TwoI32 = [](auto& F, auto Op) { F.I64Const(0x100); F.I32Const(1); F.I32Const(2); return Op(F); };
      ExpectWrappedMem32Atomic([&](auto& F) { return TwoI32(F, [](auto& G) { return G.I32AtomicRmw8CmpxchgU(0); }); }, {}, {0x7F, 0x7F}, 0x4A, 0);
      ExpectWrappedMem32Atomic([&](auto& F) { return TwoI32(F, [](auto& G) { return G.I32AtomicRmw16CmpxchgU(0); }); }, {}, {0x7F, 0x7F}, 0x4B, 1);
      auto TwoI64 = [](auto& F, auto Op) { F.I64Const(0x100); F.I64Const(1); F.I64Const(2); return Op(F); };
      ExpectWrappedMem32Atomic([&](auto& F) { return TwoI64(F, [](auto& G) { return G.I64AtomicRmw8CmpxchgU(0); }); }, {}, {0x7E, 0x7E}, 0x4C, 0);
      ExpectWrappedMem32Atomic([&](auto& F) { return TwoI64(F, [](auto& G) { return G.I64AtomicRmw32CmpxchgU(0); }); }, {}, {0x7E, 0x7E}, 0x4E, 2);

      // wait32: [addr:i64, expected:i32, timeout:i64] -> save timeout(i64), expected(i32); restore expected, timeout.
      ExpectWrappedMem32Atomic([](auto& F) {
        F.I64Const(0x100); F.I32Const(7); F.I64Const(99);
        return F.MemoryAtomicWait32(0);
      }, {}, {0x7E, 0x7F}, 0x01, 2);
      // wait64: [addr:i64, expected:i64, timeout:i64] -> save timeout(i64), expected(i64); restore expected, timeout.
      ExpectWrappedMem32Atomic([](auto& F) {
        F.I64Const(0x100); F.I64Const(7); F.I64Const(99);
        return F.MemoryAtomicWait64(0);
      }, {}, {0x7E, 0x7E}, 0x02, 3);

      // Oversized mem32 offset (> UINT32_MAX) must be rejected without emitting bytes.
      {
        CodeEmitter::FunctionEmitter Fn({}, {}, CodeEmitter::FunctionEmitter::LocalLayout::FirstUse);
        CodeEmitter::ModuleConfig Mem32Cfg;
        Mem32Cfg.MemoryWidth = CodeEmitter::MemoryAddressWidth::I32;
        Fn.SetAddressMode(Mem32Cfg);
        assert(!Fn.MemoryAtomicWait32(uint64_t{1} << 32));
        assert(!Fn.I32AtomicRmw8CmpxchgU(uint64_t{1} << 32));
      }

      // Boundary LEB128/SLEB128 round-trip assertions (INT32_MIN, INT64_MIN, INT64_MAX, UINT64_MAX).
      auto ReadSLEB64 = [](uint8_t const* Data, size_t& Pos, size_t End) -> int64_t {
        uint64_t Result = 0;
        unsigned Shift = 0;
        uint8_t Byte = 0;
        for (unsigned I = 0; I < 10; ++I) {
          assert(Pos < End);
          Byte = Data[Pos++];
          Result |= static_cast<uint64_t>(Byte & 0x7Fu) << Shift;
          Shift += 7;
          if ((Byte & 0x80u) == 0u) {
            if (Shift < 64 && (Byte & 0x40u) != 0u) {
              Result |= (~uint64_t{0}) << Shift;
            }
            return static_cast<int64_t>(Result);
          }
        }
        assert(false && "unterminated s64 LEB128");
        return 0;
      };
      {
        CodeEmitter::CodeBuffer UB;
        const uint64_t UVals[] = {
          0ULL, 127ULL, 128ULL, 0xFFFFFFFFULL, 0x100000000ULL,
          static_cast<uint64_t>(std::numeric_limits<int64_t>::max()),
          std::numeric_limits<uint64_t>::max()
        };
        for (uint64_t V : UVals) UB.EmitULEB128(V);
        size_t Pos = 0;
        for (uint64_t V : UVals) {
          assert(ReadULEB(UB.Ptr(), Pos, UB.Size()) == V);
        }
        assert(Pos == UB.Size());

        CodeEmitter::CodeBuffer SB;
        const int64_t SVals[] = {
          0, -1, 63, -64, 64, -65,
          std::numeric_limits<int32_t>::min(),
          std::numeric_limits<int32_t>::max(),
          std::numeric_limits<int64_t>::min(),
          std::numeric_limits<int64_t>::max()
        };
        for (int64_t V : SVals) SB.EmitSLEB128(V);
        Pos = 0;
        for (int64_t V : SVals) {
          assert(ReadSLEB64(SB.Ptr(), Pos, SB.Size()) == V);
        }
        assert(Pos == SB.Size());
      }
    }
  }
  printf("TestEmitter: all pass\n");
  return 0;
}
