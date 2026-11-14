/* SPDX-License-Identifier: MIT */
ENTRY(_start)

PHDRS
{
  smc PT_LOAD FILEHDR PHDRS FLAGS(7);
  stack PT_GNU_STACK FLAGS(6);
}

SECTIONS
{
  . = 0x400000 + SIZEOF_HEADERS;
  .text : { *(.text.smc) } :smc
  /DISCARD/ : { *(.note.GNU-stack) }
}
