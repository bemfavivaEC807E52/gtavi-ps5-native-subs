/* gtavi_threadblob.ld - layout of the transient stub (gtavi_threadblob.c): the SetFlip hook at offset 0, the stub
 * thread at GTAVI_STUB_THREAD_OFF (0x400), every other function after it. No data sections are kept: the build fails
 * on any relocation or RIP-relative operand instead.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
SECTIONS
{
    . = 0;
    .text : {
        KEEP(*(.text.sf))
        . = 0x90;
        KEEP(*(.text.thread))
        *(.text .text.*)
    }
    /DISCARD/ : { *(.data*) *(.rodata*) *(.bss*) *(.comment) *(.note*) *(.eh_frame*) *(.debug*) *(.llvm*) }
}
