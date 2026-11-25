// SPDX-License-Identifier: MIT
#define _LARGEFILE64_SOURCE 1
#include <cstdarg>
#include <zlib.h>

extern "C" {
uLong compressBound_ZLIB_1_2_0(uLong);
int inflateCopy_ZLIB_1_2_0(z_streamp, z_streamp);
void gzclearerr_ZLIB_1_2_0_2(gzFile);
int gzungetc_ZLIB_1_2_0_2(int, gzFile);
int gzdirect_ZLIB_1_2_2_3(gzFile);
int inflatePrime_ZLIB_1_2_2_4(z_streamp, int, int);
gzFile gzopen64_ZLIB_1_2_3_3(const char *, const char *);
z_off64_t gzseek64_ZLIB_1_2_3_3(gzFile, z_off64_t, int);
z_off64_t gztell64_ZLIB_1_2_3_3(gzFile);
int inflateReset2_ZLIB_1_2_3_4(z_streamp, int);
long inflateMark_ZLIB_1_2_3_4(z_streamp);
int gzbuffer_ZLIB_1_2_3_5(gzFile, unsigned);
z_off_t gzoffset_ZLIB_1_2_3_5(gzFile);
z_off64_t gzoffset64_ZLIB_1_2_3_5(gzFile);
int gzvprintf_ZLIB_1_2_7_1(gzFile, const char *, va_list);
int inflateGetDictionary_ZLIB_1_2_7_1(z_streamp, Bytef *, uInt *);
int deflateGetDictionary_ZLIB_1_2_9(z_streamp, Bytef *, uInt *);
int uncompress2_ZLIB_1_2_9(Bytef *, uLongf *, const Bytef *, uLong *);
z_size_t gzfread_ZLIB_1_2_9(voidp, z_size_t, z_size_t, gzFile);
z_size_t gzfwrite_ZLIB_1_2_9(voidpc, z_size_t, z_size_t, gzFile);
}

__asm__(".symver compressBound_ZLIB_1_2_0,compressBound@ZLIB_1.2.0");
__asm__(".symver inflateCopy_ZLIB_1_2_0,inflateCopy@ZLIB_1.2.0");
__asm__(".symver gzclearerr_ZLIB_1_2_0_2,gzclearerr@ZLIB_1.2.0.2");
__asm__(".symver gzungetc_ZLIB_1_2_0_2,gzungetc@ZLIB_1.2.0.2");
__asm__(".symver gzdirect_ZLIB_1_2_2_3,gzdirect@ZLIB_1.2.2.3");
__asm__(".symver inflatePrime_ZLIB_1_2_2_4,inflatePrime@ZLIB_1.2.2.4");
__asm__(".symver gzopen64_ZLIB_1_2_3_3,gzopen64@ZLIB_1.2.3.3");
__asm__(".symver gzseek64_ZLIB_1_2_3_3,gzseek64@ZLIB_1.2.3.3");
__asm__(".symver gztell64_ZLIB_1_2_3_3,gztell64@ZLIB_1.2.3.3");
__asm__(".symver inflateReset2_ZLIB_1_2_3_4,inflateReset2@ZLIB_1.2.3.4");
__asm__(".symver inflateMark_ZLIB_1_2_3_4,inflateMark@ZLIB_1.2.3.4");
__asm__(".symver gzbuffer_ZLIB_1_2_3_5,gzbuffer@ZLIB_1.2.3.5");
__asm__(".symver gzoffset_ZLIB_1_2_3_5,gzoffset@ZLIB_1.2.3.5");
__asm__(".symver gzoffset64_ZLIB_1_2_3_5,gzoffset64@ZLIB_1.2.3.5");
__asm__(".symver gzvprintf_ZLIB_1_2_7_1,gzvprintf@ZLIB_1.2.7.1");
__asm__(".symver inflateGetDictionary_ZLIB_1_2_7_1,inflateGetDictionary@ZLIB_1.2.7.1");
__asm__(".symver deflateGetDictionary_ZLIB_1_2_9,deflateGetDictionary@ZLIB_1.2.9");
__asm__(".symver uncompress2_ZLIB_1_2_9,uncompress2@ZLIB_1.2.9");
__asm__(".symver gzfread_ZLIB_1_2_9,gzfread@ZLIB_1.2.9");
__asm__(".symver gzfwrite_ZLIB_1_2_9,gzfwrite@ZLIB_1.2.9");

extern "C" int libz_versioned_intermediate_references(
  gzFile Stream, z_streamp Inflater, z_streamp Deflater, Bytef *Buffer,
  uLongf *OutputLength, uLong *InputLength, ...)
{
  va_list Args;
  va_start(Args, InputLength);

  uInt DictionaryLength = 0;
  gzclearerr_ZLIB_1_2_0_2(Stream);
  int Result = gzgets(Stream, reinterpret_cast<char *>(Buffer), 1) != nullptr;
  Result += static_cast<int>(compressBound_ZLIB_1_2_0(*OutputLength));
  Result += gzopen64_ZLIB_1_2_3_3(nullptr, "rb") != nullptr;
  Result += static_cast<int>(gzseek64_ZLIB_1_2_3_3(Stream, 0, SEEK_SET));
  Result += static_cast<int>(gztell64_ZLIB_1_2_3_3(Stream));
  Result += inflateReset2_ZLIB_1_2_3_4(Inflater, 15);
  Result += inflatePrime_ZLIB_1_2_2_4(Inflater, 0, 0);
  Result += static_cast<int>(inflateMark_ZLIB_1_2_3_4(Inflater));
  Result += gzbuffer_ZLIB_1_2_3_5(Stream, 8192);
  Result += static_cast<int>(gzoffset_ZLIB_1_2_3_5(Stream));
  Result += static_cast<int>(gzoffset64_ZLIB_1_2_3_5(Stream));
  Result += gzvprintf_ZLIB_1_2_7_1(Stream, "%d", Args);
  Result += inflateGetDictionary_ZLIB_1_2_7_1(Inflater, Buffer, &DictionaryLength);
  Result += inflateCopy_ZLIB_1_2_0(Inflater, Inflater);
  Result += deflateGetDictionary_ZLIB_1_2_9(Deflater, Buffer, &DictionaryLength);
  Result += uncompress2_ZLIB_1_2_9(Buffer, OutputLength, Buffer, InputLength);
  Result += static_cast<int>(gzfread_ZLIB_1_2_9(Buffer, 0, 1, Stream));
  Result += static_cast<int>(gzfwrite_ZLIB_1_2_9(Buffer, 0, 1, Stream));
  Result += gzungetc_ZLIB_1_2_0_2('x', Stream);
  Result += gzdirect_ZLIB_1_2_2_3(Stream);
  Result += gzsetparams(Stream, Z_DEFAULT_COMPRESSION, Z_DEFAULT_STRATEGY);
  Result += gzprintf(Stream, "%d", 1);

  va_end(Args);
  return Result;
}
