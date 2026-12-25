/* PS Vita ARMv7 ELF linker script for LLVM lld (ld.lld).
 *
 * Mirrors VitaSDK's armvita.x memory layout (2 PT_LOAD segments at 0x81000000 with
 * 64 KiB alignment and optional __sce_headroom) while avoiding GNU-ld-only constructs
 * unsupported by lld (ALIGNOF(NEXT_SECTION), low-address .stack 0x80000, and dynamic
 * .rel.* rules that would collide with --emit-relocs output).
 */

OUTPUT_FORMAT("elf32-littlearm", "elf32-bigarm", "elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(_start)

/* LLVM emits standard ARM EABI __aeabi_f2h/__aeabi_h2f helpers, while VitaSDK's libgcc.a
 * exports the ABI-identical GNU names __gnu_f2h_ieee/__gnu_h2f_ieee (both take/return in r0). */
EXTERN(__gnu_f2h_ieee __gnu_h2f_ieee)
PROVIDE(__aeabi_f2h = __gnu_f2h_ieee);
PROVIDE(__aeabi_h2f = __gnu_h2f_ieee);

PHDRS
{
  text PT_LOAD FLAGS(5); /* PF_R | PF_X */
  data PT_LOAD FLAGS(6); /* PF_R | PF_W */
}

SECTIONS
{
  PROVIDE (__executable_start = 0x81000000);
  . = 0x81000000;

  .init :
  {
    KEEP (*(SORT_NONE(.init)))
  } :text

  .text :
  {
    *(.text.unlikely .text.*_unlikely .text.unlikely.*)
    *(.text.exit .text.exit.*)
    *(.text.startup .text.startup.*)
    *(.text.hot .text.hot.*)
    *(SORT(.text.sorted.*))
    *(.text .stub .text.* .gnu.linkonce.t.*)
    *(.gnu.warning)
    *(.glue_7t) *(.glue_7) *(.vfp11_veneer) *(.v4_bx)
  } :text

  .fini :
  {
    KEEP (*(SORT_NONE(.fini)))
  } :text

  /* Orphan .vitalink.fstubs.* / .vitalink.vstubs.* sections from VitaSDK stub archives
   * are placed in :text here by lld while preserving their per-module section names
   * required by vita-elf-create. */

  PROVIDE (__etext = .);
  PROVIDE (_etext = .);
  PROVIDE (etext = .);

  .rodata : { *(.rodata .rodata.* .gnu.linkonce.r.*) } :text
  .rodata1 : { *(.rodata1) } :text

  .ARM.extab : { *(.ARM.extab* .gnu.linkonce.armextab.*) } :text
  .ARM.exidx :
  {
    PROVIDE_HIDDEN (__exidx_start = .);
    *(.ARM.exidx* .gnu.linkonce.armexidx.*)
    PROVIDE_HIDDEN (__exidx_end = .);
  } :text

  .eh_frame : { KEEP (*(.eh_frame)) *(.eh_frame.*) } :text
  .gcc_except_table : { *(.gcc_except_table .gcc_except_table.*) } :text

  /* Vita load segments require 64 KiB alignment and optional headroom for SCE metadata. */
  . = ALIGN(0x10000);
  . += DEFINED(__sce_headroom) ? __sce_headroom : 0;
  . = ALIGN(0x10000);

  .preinit_array :
  {
    PROVIDE_HIDDEN (__preinit_array_start = .);
    KEEP (*(.preinit_array))
    PROVIDE_HIDDEN (__preinit_array_end = .);
  } :data

  .init_array :
  {
    PROVIDE_HIDDEN (__init_array_start = .);
    KEEP (*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
    KEEP (*(.init_array EXCLUDE_FILE (*crtbegin.o *crtbegin?.o *crtend.o *crtend?.o ) .ctors))
    PROVIDE_HIDDEN (__init_array_end = .);
  } :data

  .fini_array :
  {
    PROVIDE_HIDDEN (__fini_array_start = .);
    KEEP (*(SORT_BY_INIT_PRIORITY(.fini_array.*) SORT_BY_INIT_PRIORITY(.dtors.*)))
    KEEP (*(.fini_array EXCLUDE_FILE (*crtbegin.o *crtbegin?.o *crtend.o *crtend?.o ) .dtors))
    PROVIDE_HIDDEN (__fini_array_end = .);
  } :data

  .ctors :
  {
    KEEP (*crtbegin.o(.ctors))
    KEEP (*crtbegin?.o(.ctors))
    KEEP (*(EXCLUDE_FILE (*crtend.o *crtend?.o ) .ctors))
    KEEP (*(SORT(.ctors.*)))
    KEEP (*(.ctors))
  } :data

  .dtors :
  {
    KEEP (*crtbegin.o(.dtors))
    KEEP (*crtbegin?.o(.dtors))
    KEEP (*(EXCLUDE_FILE (*crtend.o *crtend?.o ) .dtors))
    KEEP (*(SORT(.dtors.*)))
    KEEP (*(.dtors))
  } :data

  .jcr : { KEEP (*(.jcr)) } :data
  .data.rel.ro :
  {
    *(.data.rel.ro.local* .gnu.linkonce.d.rel.ro.local.*)
    *(.data.rel.ro .data.rel.ro.* .gnu.linkonce.d.rel.ro.*)
  } :data
  .got : { *(.got.plt) *(.igot.plt) *(.got) *(.igot) } :data

  .data :
  {
    __data_start = .;
    *(.data .data.* .gnu.linkonce.d.*)
  } :data
  .data1 : { *(.data1) } :data

  /* Managed static roots scanned by Boehm GC via __start_dn2cpp_roots..__stop_dn2cpp_roots. */
  dn2cpp_roots : ALIGN(4)
  {
    PROVIDE (__start_dn2cpp_roots = .);
    KEEP (*(dn2cpp_roots))
    PROVIDE (__stop_dn2cpp_roots = .);
  } :data

  _edata = .;
  PROVIDE (edata = .);

  .persistent : ALIGN(4)
  {
    PROVIDE (__persistent_start = .);
    *(.persistent .persistent.* .gnu.linkonce.p.*)
    . = ALIGN(4);
    PROVIDE (__persistent_end = .);
  } :data

  . = ALIGN(8);
  __bss_start = .;
  __bss_start__ = .;
  .bss :
  {
    *(.dynbss)
    *(.bss .bss.* .gnu.linkonce.b.*)
    *(COMMON)
    . = ALIGN(4);
  } :data
  _bss_end__ = .;
  __bss_end__ = .;

  .noinit (NOLOAD) : ALIGN(4)
  {
    PROVIDE (__noinit_start = .);
    *(.noinit .noinit.* .gnu.linkonce.n.*)
    . = ALIGN(4);
    PROVIDE (__noinit_end = .);
  } :data

  . = ALIGN(4);
  __end__ = .;
  _end = .;
  PROVIDE (end = .);

  .ARM.attributes 0 : { KEEP (*(.ARM.attributes)) KEEP (*(.gnu.attributes)) }
  /DISCARD/ : { *(.note.GNU-stack) *(.gnu_debuglink) *(.gnu.lto_*) *(.gnu_object_only) }
}
