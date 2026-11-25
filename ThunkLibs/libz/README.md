# libz thunk

This private thunk exposes `compressBound`, `compress2`, `uncompress`,
`uncompress2`, `crc32`, `adler32`, `crc32_z`, `adler32_z`, default-allocator streaming inflate, and
default-allocator streaming deflate. The streaming entrypoints include
`inflateInit_`, `inflateInit2_`, `inflate`, `inflateReset`, `inflateReset2`, `inflateResetKeep`,
`inflateEnd`, `deflateInit_`, `deflateInit2_`, `deflate`, `deflateReset`, and
`deflateEnd`, `inflateCopy`, and `deflateCopy`. It also exposes
`inflateSetDictionary`, `inflateGetDictionary`,
`deflateSetDictionary`, and `deflateGetDictionary` through the same default
allocator stream session. The host module links a static build of upstream zlib 1.3.1. The
guest wrappers use the ordinary x86-64 zlib ABI and marshal pointed-to buffers
through the active guest-memory helpers.

`inflateCopy` and `deflateCopy` use the pinned zlib deep-copy routines to make
independent host stream states. A destination address already present in the
shared stream registry is rejected so a live session cannot be overwritten.
Copying a valid stream to itself is a validated no-op returning `Z_OK`, matching
the pinned zlib result without leaking its old state. If publishing the copied
guest stream faults, the new host stream is ended and removed from the registry.

The leaf build script downloads the official GitHub v1.3.1 release asset when
no archive is supplied, and verifies its SHA-256 before extraction:

```text
https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
SHA-256: 9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
```

This source matches the zlib 1.3.1 pin in the Linux builder package recipe
(`sha256-acY8yFzIRYbrZ2CGODoxLnZuppsP6KZy19I9Yy77pfc=` for the unpacked source
tree). The upstream license is included as `ZLIB-LICENSE`.

The current bridge copies the complete input and capacity-sized output to
owned host buffers. Allocation failures are returned as `Z_MEM_ERROR`; for
`compress2` the guest length has already been set to zero, while `uncompress`
preserves zlib's no-write behavior for a zero initial output capacity. Guest
output is copied only up to the byte count reported by zlib, before the final
length writeback.

The streaming implementation owns each host `z_stream` in one synchronized
session registry shared by inflate and deflate. Tokens are unique across both
families, and each operation checks the family tag before using a session.
Input and output are staged through guest-memory copies. The reset operations
keep the existing host stream, allocator, and session token. `inflateResetKeep`
also retains the decoded history window and is exported at `ZLIB_1.2.5.2`.
The default allocator profile is supported: guest-visible `zalloc` and
`zfree` fields contain valid guest callback addresses, while custom callbacks
are rejected and never invoked by host zlib. zlib diagnostics are mapped to
guest-side static strings, so host pointers do not escape into guest state.
Dictionary input is read in bounded chunks while retaining only the
window-sized suffix. Wrapped dictionary checksums cover the complete input.
Get-dictionary copies bytes before the optional length output, preserving
zlib's alias behavior. The streaming surface does not implement `deflateParams`,
custom allocators, or floating-point environment behavior.

The gzip I/O and control bridges carry zlib's errno through the generated
host/guest packet and restore it after guest-buffer copies or session cleanup.
The `gzerror` begin/copy helpers remain errno-neutral: their status, message,
and out-of-memory result are handled by the manual guest wrapper.

`uncompress2` snapshots `sourceLen` before `destLen`; with distinct pointers it
writes back the consumed compressed input length, excluding trailing bytes.
When the guest pointers alias, the final `destLen` write wins, as in zlib. Its
zero-capacity path leaves `destLen` unchanged while retaining zlib's internal
one-byte validation buffer. Pointer validation errors come from the pinned
zlib function without dereferencing guest addresses.

The wrappers preserve zlib's NULL-pointer validation order by passing NULL to
the real zlib entry point when that pointer is semantically invalid, without
dereferencing guest memory. A zero-capacity `compress2` call keeps a non-NULL
local output pointer so zlib returns `Z_BUF_ERROR`; a zero-capacity
`uncompress` call retains zlib's private one-byte validation buffer and does
not write the caller's length field.

The checksum wrappers read guest input through owned 4 KiB chunks and update
the real zlib checksum incrementally. A NULL input retains zlib's reset values
(`crc32` returns zero and `adler32` returns one) without reading guest memory;
a non-NULL zero-length input preserves the caller's seed. The original APIs
take zlib's `uInt` length. The `ZLIB_1.2.9` variants take the full x86-64
`z_size_t` length.
