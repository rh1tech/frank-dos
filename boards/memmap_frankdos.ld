/* frank-dos: the SDK's rp2350 memmap_default.ld (2.2.0) with the CPU overlay
 * below (murm386's), the native application ABI's table at 0x10100000 and
 * the FreeDOS kernel's data at the top of PSRAM; with frank-sdk's symbols
 * (its PSRAM sections empty: the guest's RAM is all of the PSRAM, the
 * firmware's .psram_bss goes with the kernel's data) */
/* Based on GCC ARM embedded samples.
   Defines the following symbols for use by code:
    __exidx_start
    __exidx_end
    __etext
    __data_start__
    __preinit_array_start
    __preinit_array_end
    __init_array_start
    __init_array_end
    __fini_array_start
    __fini_array_end
    __data_end__
    __bss_start__
    __bss_end__
    __end__
    end
    __HeapLimit
    __StackLimit
    __StackTop
    __stack (== StackTop)
*/

MEMORY
{
    /* frank-dos: the native application ABI's system table at 0x10100000
     * (murm386's address, fixed in every application): flash in three parts */
    FLASH(rx) : ORIGIN = 0x10000000, LENGTH = 1M
    DOS_API(rx) : ORIGIN = 0x10100000, LENGTH = 4k
    FLASH_HI(rx) : ORIGIN = 0x10101000, LENGTH = 15M - 4k
    RAM(rwx) : ORIGIN =  0x20000000, LENGTH = 512k
    SCRATCH_X(rwx) : ORIGIN = 0x20080000, LENGTH = 4k
    SCRATCH_Y(rwx) : ORIGIN = 0x20081000, LENGTH = 4k
    /* frank-dos: the native arena in the PSRAM behind the guest's VGA window,
     * A0000h-BFFFFh, which no guest access gets to (fdos/dosrt.h): the FreeDOS
     * kernel's data, then its coroutine stacks */
    PSRAM_FDOS(rwx) : ORIGIN = 0x110A0000, LENGTH = 118k
    PSRAM(rwx) : ORIGIN = 0x11000000, LENGTH = 8192k
}

ENTRY(_entry_point)

SECTIONS
{
    .flash_begin : {
        __flash_binary_start = .;
    } > FLASH

    /* The bootrom will enter the image at the point indicated in your
       IMAGE_DEF, which is usually the reset handler of your vector table.

       The debugger will use the ELF entry point, which is the _entry_point
       symbol, and in our case is *different from the bootrom's entry point.*
       This is used to go back through the bootrom on debugger launches only,
       to perform the same initial flash setup that would be performed on a
       cold boot.
    */

    /* frank-dos: the FreeDOS kernel's code and constants above the table
     * (the first megabyte is the rest of the firmware's) */
    .fdos_text : {
        . = ALIGN(4);
        *libfdos.a:*(.text* .rodata*)
        . = ALIGN(4);
        /* src/tcore (jit=5): below 0x10200000, its tables' encoding of flash */
        /* (what fast32p calls, in one piece: src/tcore/lent_code.h) */
        . = ALIGN(8);
        __start_lent_text = .;
        *libtcore.a:*(lent_text)
        *libtcore.a:tc_fpu.c.o*(.text*)
        . = ALIGN(8);
        __stop_lent_text = .;
        *libtcore.a:*(.text* .rodata* .xrip_cold* .lent*)
        __tc_flash_end__ = .;
        . = ALIGN(4);
        *(.flash_hi_data*)      /* the built-in system diskette (tools/mkfloppy.py) */
        . = ALIGN(4);
    } > FLASH_HI

    .text : {
        __logical_binary_start = .;
        KEEP (*(.vectors))
        KEEP (*(.binary_info_header))
        __binary_info_header_end = .;
        KEEP (*(.embedded_block))
        __embedded_block_end = .;
        KEEP (*(.reset))
        /* TODO revisit this now memset/memcpy/float in ROM */
        /* bit of a hack right now to exclude all floating point and time critical (e.g. memset, memcpy) code from
         * FLASH ... we will include any thing excluded here in .data below by default */
        *(.init)
        *libgcc.a:cmse_nonsecure_call.o
        /* frank-dos: libm and libgcc's complex arithmetic in flash (the native
         * application ABI's slots pull them in; SRAM is short) */
        *libgcc.a:_muldc3.o(.text*) *libgcc.a:_divdc3.o(.text*)
        *libgcc.a:_mulsc3.o(.text*) *libgcc.a:_divsc3.o(.text*)
        *(EXCLUDE_FILE(*libgcc.a: *libc.a:*lib_a-mem*.o) .text*)
        *(.fini)
        /* Pull all c'tors into .text */
        *crtbegin.o(.ctors)
        *crtbegin?.o(.ctors)
        *(EXCLUDE_FILE(*crtend?.o *crtend.o) .ctors)
        *(SORT(.ctors.*))
        *(.ctors)
        /* Followed by destructors */
        *crtbegin.o(.dtors)
        *crtbegin?.o(.dtors)
        *(EXCLUDE_FILE(*crtend?.o *crtend.o) .dtors)
        *(SORT(.dtors.*))
        *(.dtors)

        . = ALIGN(4);
        /* preinit data */
        PROVIDE_HIDDEN (__preinit_array_start = .);
        KEEP(*(SORT(.preinit_array.*)))
        KEEP(*(.preinit_array))
        PROVIDE_HIDDEN (__preinit_array_end = .);

        . = ALIGN(4);
        /* init data */
        PROVIDE_HIDDEN (__init_array_start = .);
        KEEP(*(SORT(.init_array.*)))
        KEEP(*(.init_array))
        PROVIDE_HIDDEN (__init_array_end = .);

        . = ALIGN(4);
        /* finit data */
        PROVIDE_HIDDEN (__fini_array_start = .);
        *(SORT(.fini_array.*))
        *(.fini_array)
        PROVIDE_HIDDEN (__fini_array_end = .);

        *(.eh_frame*)
        . = ALIGN(4);
    } > FLASH

    /* Note the boot2 section is optional, and should be discarded if there is
       no reference to it *inside* the binary, as it is not called by the
       bootrom. (The bootrom performs a simple best-effort XIP setup and
       leaves it to the binary to do anything more sophisticated.) However
       there is still a size limit of 256 bytes, to ensure the boot2 can be
       stored in boot RAM.

       Really this is a "XIP setup function" -- the name boot2 is historic and
       refers to its dual-purpose on RP2040, where it also handled vectoring
       from the bootrom into the user image.
    */

    .boot2 : {
        __boot2_start__ = .;
        *(.boot2)
        __boot2_end__ = .;
    } > FLASH

    ASSERT(__boot2_end__ - __boot2_start__ <= 256,
        "ERROR: Pico second stage bootloader must be no more than 256 bytes in size")

    .rodata : {
        *(EXCLUDE_FILE(*libgcc.a: *libc.a:*lib_a-mem*.o *libm.a:) .rodata*)
        *(.srodata*)
        . = ALIGN(4);
        *(SORT_BY_ALIGNMENT(SORT_BY_NAME(.flashdata*)))
        . = ALIGN(4);
    } > FLASH

    .ARM.extab :
    {
        *(.ARM.extab* .gnu.linkonce.armextab.*)
    } > FLASH

    __exidx_start = .;
    .ARM.exidx :
    {
        *(.ARM.exidx* .gnu.linkonce.armexidx.*)
    } > FLASH
    __exidx_end = .;

    /* Machine inspectable binary information */
    . = ALIGN(4);
    __binary_info_start = .;
    .binary_info :
    {
        KEEP(*(.binary_info.keep.*))
        *(.binary_info.*)
    } > FLASH
    __binary_info_end = .;
    . = ALIGN(4);

    .ram_vector_table (NOLOAD): {
        *(.ram_vector_table)
    } > RAM

    .uninitialized_data (NOLOAD): {
        . = ALIGN(4);
        *(.uninitialized_data*)
    } > RAM

    .dos_api_area : {
        __dos_api_area__ = .;
        KEEP(*(.dos_api*))
        __dos_api_area_end__ = .;
    } > DOS_API

    /* frank-dos: the FreeDOS kernel's data in PSRAM (copied, zeroed by
     * dosrt_psram_init once PSRAM is up; crt0 runs before it). fatfs.cpp's
     * .bss stays in SRAM: its static constructor runs before main. */
    .fdos_data : {
        . = ALIGN(4);
        __fdos_data_start__ = .;
        *libfdos.a:*(.data .data.*)
        . = ALIGN(4);
        __fdos_data_end__ = .;
    } > PSRAM_FDOS AT> FLASH
    __fdos_data_source__ = LOADADDR(.fdos_data);
    .fdos_bss (NOLOAD) : {
        . = ALIGN(4);
        __fdos_bss_start__ = .;
        EXCLUDE_FILE(*libfdos.a:fatfs.cpp.o) *libfdos.a:*(.bss .bss.* COMMON)
        *(.psram_bss*)
        . = ALIGN(4);
        __fdos_bss_end__ = .;
    } > PSRAM_FDOS
    /* what is seldom used and may be slow: files, the console, the welcome. Its
     * SRAM is for the guest (tcore_spare()). main() clears it before anything
     * else, as the config is read long before dosrt_psram_init(). */
    .cold_bss (NOLOAD) : {
        . = ALIGN(8);
        __cold_bss_start__ = .;
        *int13.c.o(.bss.hd .bss.fd)
        *welcome.c.o(.bss.table)
        *console.c.o(.bss.line .bss.buf.* .bss.cmds)
        *frank_storage.c.o(.bss.fs .bss.xfer_f .bss.xfer_buf)
        *ff.c.o(.bss.DirBuf .bss.LfnBuf)
        *disk.c.o(.bss.sectorbuffer)
        *autotype.c.o(.bss.queue)
        *netredirect.c.o(.bss.transfer_buffer .bss.find_fileinfo.* .bss.new_path.* .bss.current_remote_dir)
        *main.c.o(.bss.util_fil .bss.fno.* .bss.path.* .bss.l.* .bss.buf.*)
        . = ALIGN(8);
        __cold_bss_end__ = .;
    } > PSRAM_FDOS

    /* frank-sdk's PSRAM sections, empty (its psram.c copies and zeroes them) */
    __psram_data_start__ = ORIGIN(PSRAM);
    __psram_data_end__ = ORIGIN(PSRAM);
    __psram_data_load__ = ORIGIN(PSRAM);
    __psram_bss_start__ = ORIGIN(PSRAM);
    __psram_bss_end__ = ORIGIN(PSRAM);
    __psram_heap_start__ = ORIGIN(PSRAM) + LENGTH(PSRAM);
    __psram_heap_end__ = ORIGIN(PSRAM) + LENGTH(PSRAM);

    .data : {
        __data_start__ = .;
        *(vtable)

        /* (frank-dos: libxlat's go to the overlay's jit variant, below) */
        *(EXCLUDE_FILE(*libxlat.a:* *libtcore.a:*) .time_critical*)

        /* remaining .text and .rodata; i.e. stuff we exclude above because we want it in RAM */
        *(.text*)
        . = ALIGN(4);
        *(.rodata*)
        . = ALIGN(4);

        *(.data*)
        *(.sdata*)

        . = ALIGN(4);
        *(.after_data.*)
        . = ALIGN(4);
        /* preinit data */
        PROVIDE_HIDDEN (__mutex_array_start = .);
        KEEP(*(SORT(.mutex_array.*)))
        KEEP(*(.mutex_array))
        PROVIDE_HIDDEN (__mutex_array_end = .);

        *(.jcr)
        . = ALIGN(4);
    } > RAM AT> FLASH

    .tdata : {
        . = ALIGN(4);
		*(.tdata .tdata.* .gnu.linkonce.td.*)
        /* All data end */
        __tdata_end = .;
    } > RAM AT> FLASH
    PROVIDE(__data_end__ = .);

    /* __etext is (for backwards compatibility) the name of the .data init source pointer (...) */
    __etext = LOADADDR(.data);

    /* murm386 (BOARD=NX with CPU_JIT16): the CPU's overlay. Two variants
     * linked to run at the same SRAM address, loaded from flash; one is
     * copied there at boot by the jit setting (src/exec1_ovl.c): the full
     * interpreter (.ovl_classic: protected mode as fast as before the JIT)
     * or the compact interpreter with the real-mode JIT and its cache
     * (.ovl_jit). Outside crt0's .data copy, which knows nothing of it. */
    OVERLAY : NOCROSSREFS {
        .ovl_classic { KEEP(*(.ovl_classic*)) . = ALIGN(4); }
        /* frank-dos: with CPU_XLAT, DnCraptor's translator's SRAM too, its
         * hot code and its .bss (zeros in flash, copied with the rest) */
        .ovl_jit { KEEP(*(.ovl_jit*)) *libxlat.a:*(.time_critical* .bss .bss.* COMMON) . = ALIGN(4); }
        .ovl_fx16 { KEEP(*(.ovl_fx16*)) . = ALIGN(4); }
        /* frank-dos: the fourth, fastblock16.inc's block engine (jit=3) */
        .ovl_fb { KEEP(*(.ovl_fb*)) . = ALIGN(4); }
        /* frank-dos: the fifth, src/xjit's translator and its code cache (jit=4) */
        .ovl_xj { KEEP(*(.ovl_xj*)) KEEP(*(.ovl_fc*)) . = ALIGN(4); }
        /* frank-dos: the sixth, src/tcore (jit=5): murm386's core. Behind it, up
         * to the end of the largest variant, is the arena of its traces */
        .ovl_fast { *libtcore.a:*(.time_critical* .ram_4_ext_code* .data .data.* .bss .bss.* COMMON) . = ALIGN(8); }
    } > RAM AT> FLASH_HI
    __ovl_end = .;
    __ovl_fast_lma = LOADADDR(.ovl_fast);
    __ovl_fast_size = SIZEOF(.ovl_fast);
    __tc_arena_start__ = ADDR(.ovl_fast) + SIZEOF(.ovl_fast);
    __xlat_arena_end__ = __ovl_end & ~7;
    ASSERT(__tc_flash_end__ <= 0x10200000, "src/tcore's code must be in the first 2 MB of flash")
    /* fast32 (src/tcore/fast32_m33.S), copied into that arena while a program
     * of protected mode runs: what all of its variants have, and one of them */
    .fast32 __tc_arena_start__ : {
        __fast32_start__ = .;
        KEEP(*(.fast32.both .fast32.both.*))
        . = ALIGN(8);
        __fast32_own__ = .;
    } AT > FLASH_HI
    __fast32_source__ = LOADADDR(.fast32);
    OVERLAY __fast32_own__ : NOCROSSREFS AT(LOADADDR(.fast32) + SIZEOF(.fast32)) {
        .fast32f {
            KEEP(*(.fast32.text .fast32.text.*))
            . = ALIGN(8);
            KEEP(*(.fast32.data .fast32.data.*))
            . = ALIGN(8);
            __fast32f_end__ = .;
        }
        .fast32p {
            KEEP(*(.fast32p.text .fast32p.text.*))
            . = ALIGN(8);
            KEEP(*(.fast32p.data .fast32p.data.*))
            . = ALIGN(8);
            __fast32p_end__ = .;
        }
        .fast32s {
            KEEP(*(.fast32s.text .fast32s.text.*))
            . = ALIGN(8);
            KEEP(*(.fast32s.data .fast32s.data.*))
            . = ALIGN(8);
            __fast32s_end__ = .;
        }
    }
    __fast32f_source__ = LOADADDR(.fast32f);
    __fast32p_source__ = LOADADDR(.fast32p);
    __fast32s_source__ = LOADADDR(.fast32s);
    ASSERT(__fast32p_end__ + 8192 + 32768 <= __xlat_arena_end__, "src/tcore: too little SRAM for the traces")
    PROVIDE(__ovl_vma = ADDR(.ovl_classic));
    PROVIDE(__ovl_classic_lma = LOADADDR(.ovl_classic));
    PROVIDE(__ovl_classic_size = SIZEOF(.ovl_classic));
    PROVIDE(__ovl_jit_lma = LOADADDR(.ovl_jit));
    PROVIDE(__ovl_jit_size = SIZEOF(.ovl_jit));
    /* frank-dos: the third, fastloop16.inc with a compact cpu_exec1 (jit=2) */
    PROVIDE(__ovl_fx16_lma = LOADADDR(.ovl_fx16));
    PROVIDE(__ovl_fx16_size = SIZEOF(.ovl_fx16));
    PROVIDE(__ovl_fb_lma = LOADADDR(.ovl_fb));
    PROVIDE(__ovl_fb_size = SIZEOF(.ovl_fb));
    PROVIDE(__ovl_xj_lma = LOADADDR(.ovl_xj));
    PROVIDE(__ovl_xj_size = SIZEOF(.ovl_xj));

    .tbss __ovl_end (NOLOAD) : {
        . = ALIGN(4);
        __bss_start__ = .;
        __tls_base = .;
        *(.tbss .tbss.* .gnu.linkonce.tb.*)
        *(.tcommon)

        __tls_end = .;
    } > RAM

    .bss (NOLOAD) : {
        . = ALIGN(4);
        __tbss_end = .;

        *(SORT_BY_ALIGNMENT(SORT_BY_NAME(.bss*)))
        *(.sram_bss*) /* frank-sdk */
        *(COMMON)
        PROVIDE(__global_pointer$ = . + 2K);
        *(.sbss*)
        . = ALIGN(4);
        __bss_end__ = .;
    } > RAM

    .heap (NOLOAD):
    {
        __end__ = .;
        end = __end__;
        KEEP(*(.heap*))
    } > RAM
    /* historically on GCC sbrk was growing past __HeapLimit to __StackLimit, however
       to be more compatible, we now set __HeapLimit explicitly to where the end of the heap is */
    __HeapLimit = ORIGIN(RAM) + LENGTH(RAM);

    /* Start and end symbols must be word-aligned */
    .scratch_x : {
        __scratch_x_start__ = .;
        *(.scratch_x.hdmi_pal) /* frank-sdk: PIO HDMI's 4 KB-aligned palette table, the bank's start */
        *(.scratch_x.*)
        . = ALIGN(4);
        __scratch_x_end__ = .;
    } > SCRATCH_X AT > FLASH
    __scratch_x_source__ = LOADADDR(.scratch_x);

    .scratch_y : {
        __scratch_y_start__ = .;
        *(.scratch_y.hdmi_tab) /* frank-sdk: PIO HDMI's 4 KB-aligned table, the bank's start */
        *(.scratch_y.*)
        . = ALIGN(4);
        __scratch_y_end__ = .;
    } > SCRATCH_Y AT > FLASH
    __scratch_y_source__ = LOADADDR(.scratch_y);

    /* .stack*_dummy section doesn't contains any symbols. It is only
     * used for linker to calculate size of stack sections, and assign
     * values to stack symbols later
     *
     * stack1 section may be empty/missing if platform_launch_core1 is not used */

    /* by default we put core 0 stack at the end of scratch Y, so that if core 1
     * stack is not used then all of SCRATCH_X is free.
     */
    .stack1_dummy (NOLOAD):
    {
        *(.stack1*)
    } > SCRATCH_X
    .stack_dummy (NOLOAD):
    {
        KEEP(*(.stack*))
    } > SCRATCH_Y

    .flash_end : {
        KEEP(*(.embedded_end_block*))
        PROVIDE(__flash_binary_end = .);
    } > FLASH =0xaa

    /* stack limit is poorly named, but historically is maximum heap ptr */
    __StackLimit = ORIGIN(RAM) + LENGTH(RAM);
    __StackOneTop = ORIGIN(SCRATCH_X) + LENGTH(SCRATCH_X);
    __StackTop = ORIGIN(SCRATCH_Y) + LENGTH(SCRATCH_Y);
    __StackOneBottom = __StackOneTop - SIZEOF(.stack1_dummy);
    __StackBottom = __StackTop - SIZEOF(.stack_dummy);
    PROVIDE(__stack = __StackTop);

    /* picolibc and LLVM */
    PROVIDE (__heap_start = __end__);
    PROVIDE (__heap_end = __HeapLimit);
    PROVIDE( __tls_align = MAX(ALIGNOF(.tdata), ALIGNOF(.tbss)) );
    PROVIDE( __tls_size_align = (__tls_size + __tls_align - 1) & ~(__tls_align - 1));
    PROVIDE( __arm32_tls_tcb_offset = MAX(8, __tls_align) );

    /* llvm-libc */
    PROVIDE (_end = __end__);
    PROVIDE (__llvm_libc_heap_limit = __HeapLimit);

    PROVIDE(__frank_flash_reserve = 16M);   /* frank-sdk: nothing kept in flash after the firmware */

    /* Check if data + heap + stack exceeds RAM limit */
    ASSERT(__StackLimit >= __HeapLimit, "region RAM overflowed")
    /* (less heap and the boot stops in the boot ROM: smaller XJ_CODE_BYTES) */
    ASSERT(__HeapLimit - __end__ >= 37 * 1024, "under 37 KB of heap left, the boot needs them: lower XJ_CODE_BYTES")

    ASSERT( __binary_info_header_end - __logical_binary_start <= 1024, "Binary info must be in first 1024 bytes of the binary")
    ASSERT( __embedded_block_end - __logical_binary_start <= 4096, "Embedded block must be in first 4096 bytes of the binary")

    /* todo assert on extra code */
}

