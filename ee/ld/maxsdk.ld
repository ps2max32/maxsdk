/* Linker script for maxsdk EE programs (lld). */

OUTPUT_ARCH(mips)
ENTRY(__start)

/* EE main memory below 0x100000 is the kernel's and the loader's (ps2link
   at 0x88000 - 0x100000); the stack is after the program (.stack), the heap
   from _end to the top of memory. A program linked with
   --defsym=__mx_base=<address> starts there instead. One linked with --defsym=__mx_top=<address> also
   ends there, its stack just below it: a resident program that leaves the
   memory above to others (mxlink has a script of its own). The stack's size
   is 128 KiB, or --defsym=__mx_stack_size=<bytes> (a --defsym of
   __stack_size itself comes after the PROVIDEs below have used it). */
MEMORY {
  ram : ORIGIN = DEFINED(__mx_base) ? __mx_base : 0x00100000,
        LENGTH = (DEFINED(__mx_top) ? __mx_top : 0x02000000) -
                 (DEFINED(__mx_base) ? __mx_base : 0x00100000)
  spr : ORIGIN = 0x70000000, LENGTH = 16K
}

PHDRS {
  text PT_LOAD;
  note PT_NOTE;
}

SECTIONS {
  .text ORIGIN(ram) : {
    __text_start = .;
    KEEP(*(.text.start))
    *(.text .text.*)
    __text_end = .;
  } >ram :text

  /* libmxk's note for the kernel (src/base/kstubs.c): in the text segment
     and a PT_NOTE of its own */
  .note.mxk : ALIGN(4) { KEEP(*(.note.mxk .note.mxk.*)) KEEP(*(.note.gnu.build-id)) } >ram :text :note

  /* VU microcode, kept 16-byte aligned so it can be sent with MPG. */
  .vutext : ALIGN(16) { *(.vutext .vutext.*) } >ram :text

  .rodata : ALIGN(128) { *(.rodata .rodata.*) *(.rdata) } >ram

  .init_array : ALIGN(16) {
    __init_array_start = .;
    KEEP(*(SORT(.init_array.*)))
    KEEP(*(.init_array))
    __init_array_end = .;
  } >ram

  .data : ALIGN(128) { *(.data .data.*) } >ram

  _gp = ALIGN(128) + 0x7ff0;
  .sdata : ALIGN(128) { *(.lit4) *(.lit8) *(.sdata .sdata.*) } >ram

  /* Packet data: aligned to a cache line, so a write back never touches a
     neighbour. */
  .mx.packets : ALIGN(64) { *(.mx.packets .mx.packets.*) . = ALIGN(64); } >ram

  .bss (NOLOAD) : ALIGN(128) {
    __bss_start = .;
    /* MX_DMA_LINES (<mx/cpu.h>): each variable on lines of its own, the
       last one too */
    *(.bss.mx.lines)
    . = ALIGN(64);
    *(.sbss .sbss.*) *(.scommon)
    *(.bss .bss.*) *(COMMON)
    . = ALIGN(16);
    __bss_end = .;
  } >ram
  /* The main stack (crt0's SetupThread), in the core after the program and
     not at the top of memory, so that it moves with the core when the kernel
     puts that at a physical run of its own (docs/mx-os-plan.md, step 2b). A
     program with __mx_top has it below that instead. */
  .stack (NOLOAD) : ALIGN(64) {
    __mx_main_stack = .;
    . += DEFINED(__mx_top) ? 0 : (DEFINED(__mx_stack_size) ? __mx_stack_size : 128 * 1024);
  } >ram
  _end = .;

  /* Scratchpad: 16 KiB at 0x7000_0000, not loaded, not cleared. */
  .spr (NOLOAD) : { *(.spr .spr.*) } >spr

  /DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) *(.gnu.attributes) *(.comment) *(.pdr) }

  PROVIDE(__stack_size = DEFINED(__mx_stack_size) ? __mx_stack_size : 128 * 1024);
  PROVIDE(__stack = DEFINED(__mx_top) ? __mx_top - __stack_size : __mx_main_stack);
}

ASSERT(_end <= ORIGIN(ram) + LENGTH(ram),
       "the program and its stack do not fit")
