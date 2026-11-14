// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
constexpr std::size_t DictionarySize = 1024;
constexpr std::size_t PlainSize = 3080;

bool MakeFixture(std::vector<Bytef>* Dictionary, std::vector<Bytef>* Plain) {
  Dictionary->resize(DictionarySize);
  for (std::size_t Index = 0; Index < Dictionary->size(); ++Index) {
    (*Dictionary)[Index] = static_cast<Bytef>((Index * 31 + (Index >> 2)) & 0xff);
  }
  Plain->resize(PlainSize);
  for (std::size_t Index = 0; Index < 3072; ++Index) {
    (*Plain)[Index] = (*Dictionary)[(Index * 7 + 19) % Dictionary->size()];
  }
  const Bytef Tail[] {0x00, 0xff, 0x52, 0x44, 0x00, 0x7e, 0x18, 0x99};
  std::memcpy(Plain->data() + 3072, Tail, sizeof(Tail));
  return true;
}

bool DeflateWithDictionary(const std::vector<Bytef>& Dictionary,
                           const std::vector<Bytef>& Plain,
                           std::vector<Bytef>* Compressed) {
  z_stream Stream {};
  if (::deflateInit(&Stream, Z_BEST_COMPRESSION) != Z_OK) {
    return false;
  }

  // The bridge must preserve these public cursors without dereferencing them
  // when it snapshots the dictionary input.
  Stream.next_in = reinterpret_cast<Bytef*>(static_cast<uintptr_t>(1));
  Stream.avail_in = 29;
  const uLong DictionaryAdler = ::adler32(1L, Dictionary.data(), Dictionary.size());
  const int SetDictionary = ::deflateSetDictionary(
    &Stream, Dictionary.data(), static_cast<uInt>(Dictionary.size()));
  if (SetDictionary != Z_OK || Stream.total_in != Dictionary.size() ||
      Stream.adler != DictionaryAdler || Stream.avail_in != 29 ||
      reinterpret_cast<uintptr_t>(Stream.next_in) != 1) {
    (void)::deflateEnd(&Stream);
    return false;
  }

  std::vector<Bytef> CurrentDictionary(Dictionary.size());
  uInt CurrentDictionaryLength {};
  if (::deflateGetDictionary(&Stream, CurrentDictionary.data(), &CurrentDictionaryLength) != Z_OK ||
      CurrentDictionaryLength != Dictionary.size() || CurrentDictionary != Dictionary) {
    (void)::deflateEnd(&Stream);
    return false;
  }

  Stream.next_in = Z_NULL;
  Stream.avail_in = 0;
  Stream.next_out = Z_NULL;
  Stream.avail_out = 0;
  Compressed->assign(compressBound(Plain.size()), 0);
  std::size_t Submitted {};
  unsigned Calls {};
  int Result {Z_OK};
  while (Calls++ < 4096) {
    if (Stream.avail_in == 0 && Submitted < Plain.size()) {
      const std::size_t Count = std::min<std::size_t>(17, Plain.size() - Submitted);
      Stream.next_in = const_cast<Bytef*>(Plain.data() + Submitted);
      Stream.avail_in = static_cast<uInt>(Count);
      Submitted += Count;
    }
    if (Stream.avail_out == 0) {
      const std::size_t Produced = static_cast<std::size_t>(Stream.total_out);
      if (Produced >= Compressed->size()) {
        (void)::deflateEnd(&Stream);
        return false;
      }
      Stream.next_out = Compressed->data() + Produced;
      Stream.avail_out = static_cast<uInt>(std::min<std::size_t>(31, Compressed->size() - Produced));
    }

    const uInt InputBefore = Stream.avail_in;
    const uInt OutputBefore = Stream.avail_out;
    Result = ::deflate(&Stream, Submitted == Plain.size() ? Z_FINISH : Z_NO_FLUSH);
    if (Result == Z_STREAM_END) {
      break;
    }
    if (Result != Z_OK && Result != Z_BUF_ERROR) {
      (void)::deflateEnd(&Stream);
      return false;
    }
    if (InputBefore == Stream.avail_in && OutputBefore == Stream.avail_out &&
        Stream.avail_in != 0 && Stream.avail_out != 0) {
      (void)::deflateEnd(&Stream);
      return false;
    }
  }

  const uLong Produced = Stream.total_out;
  const bool CompressedSuccessfully = Result == Z_STREAM_END &&
    Stream.total_in == Dictionary.size() + Plain.size() && Produced != 0 &&
    Produced <= Compressed->size();
  if (CompressedSuccessfully) {
    Compressed->resize(static_cast<std::size_t>(Produced));
  }
  const bool Ended = ::deflateEnd(&Stream) == Z_OK;
  return CompressedSuccessfully && Ended;
}

bool FinishInflate(z_streamp Stream, const std::vector<Bytef>& Compressed,
                   const std::vector<Bytef>& Plain) {
  std::vector<Bytef> Output(Plain.size() + 64);
  Stream->next_out = Output.data();
  Stream->avail_out = static_cast<uInt>(Output.size());
  unsigned Calls {};
  int Result {Z_OK};
  while (Calls++ < 4096) {
    const uInt OutputBefore = Stream->avail_out;
    Result = ::inflate(Stream, Z_NO_FLUSH);
    if (Result == Z_STREAM_END) {
      break;
    }
    if (Result != Z_OK && Result != Z_BUF_ERROR) {
      return false;
    }
    if (OutputBefore == Stream->avail_out && Stream->avail_in != 0 &&
        Stream->avail_out != 0) {
      return false;
    }
  }

  const std::size_t Produced = Output.size() - Stream->avail_out;
  const bool InputConsumed = Stream->avail_in == 0 &&
    Stream->next_in == Compressed.data() + Compressed.size();
  return Result == Z_STREAM_END && InputConsumed && Produced == Plain.size() &&
         Stream->total_out == Plain.size() &&
         std::memcmp(Output.data(), Plain.data(), Plain.size()) == 0;
}

bool InflateWithDictionary(const std::vector<Bytef>& Dictionary,
                           const std::vector<Bytef>& Plain,
                           const std::vector<Bytef>& Compressed) {
  std::vector<Bytef> WrongDictionary = Dictionary;
  WrongDictionary[17] ^= 0x80;
  z_stream Stream {};
  if (::inflateInit(&Stream) != Z_OK) {
    return false;
  }

  Stream.next_in = const_cast<Bytef*>(Compressed.data());
  Stream.avail_in = static_cast<uInt>(Compressed.size());
  std::vector<Bytef> Output(Plain.size() + 64);
  Stream.next_out = Output.data();
  Stream.avail_out = static_cast<uInt>(Output.size());
  const int NeedDictionary = ::inflate(&Stream, Z_NO_FLUSH);
  const uLong DictionaryAdler = ::adler32(1L, Dictionary.data(), Dictionary.size());
  if (NeedDictionary != Z_NEED_DICT || Stream.adler != DictionaryAdler ||
      ::inflateSetDictionary(&Stream, WrongDictionary.data(), WrongDictionary.size()) != Z_DATA_ERROR ||
      ::inflateSetDictionary(&Stream, Dictionary.data(), Dictionary.size()) != Z_OK) {
    (void)::inflateEnd(&Stream);
    return false;
  }

  std::vector<Bytef> CurrentDictionary(Dictionary.size());
  uInt CurrentDictionaryLength {};
  if (::inflateGetDictionary(&Stream, CurrentDictionary.data(), &CurrentDictionaryLength) != Z_OK ||
      CurrentDictionaryLength != Dictionary.size() || CurrentDictionary != Dictionary ||
      !FinishInflate(&Stream, Compressed, Plain)) {
    (void)::inflateEnd(&Stream);
    return false;
  }

  if (::inflateReset(&Stream) != Z_OK) {
    (void)::inflateEnd(&Stream);
    return false;
  }
  uInt ResetDictionaryLength = UINT32_MAX;
  if (::inflateGetDictionary(&Stream, Z_NULL, &ResetDictionaryLength) != Z_OK ||
      ResetDictionaryLength != 0) {
    (void)::inflateEnd(&Stream);
    return false;
  }

  Stream.next_in = const_cast<Bytef*>(Compressed.data());
  Stream.avail_in = static_cast<uInt>(Compressed.size());
  Stream.next_out = Output.data();
  Stream.avail_out = static_cast<uInt>(Output.size());
  const int ReplayedNeedDictionary = ::inflate(&Stream, Z_NO_FLUSH);
  if (ReplayedNeedDictionary != Z_NEED_DICT ||
      ::inflateSetDictionary(&Stream, Dictionary.data(), Dictionary.size()) != Z_OK ||
      !FinishInflate(&Stream, Compressed, Plain)) {
    (void)::inflateEnd(&Stream);
    return false;
  }
  return ::inflateEnd(&Stream) == Z_OK;
}
} // namespace

int main() {
  std::vector<Bytef> Dictionary;
  std::vector<Bytef> Plain;
  std::vector<Bytef> Compressed;
  if (!MakeFixture(&Dictionary, &Plain) ||
      !DeflateWithDictionary(Dictionary, Plain, &Compressed) ||
      !InflateWithDictionary(Dictionary, Plain, Compressed)) {
    std::fprintf(stderr, "libz dictionary consumer failed\n");
    return 1;
  }
  std::puts("LIBZ_DICTIONARY_STREAM_OK");
  return 0;
}
