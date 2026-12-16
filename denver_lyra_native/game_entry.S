#include "denver_target.h"

#ifndef LOADER_BYTES
#error LOADER_BYTES must match the padded flash loader
#endif
#ifndef LOADER_DIGEST
#error LOADER_DIGEST must match the padded flash loader
#endif

#define BACK_HANDOFF_MS 500

    .section .bss
    .align 4
    .global music_flag
music_flag:
    .space 4
back_handoff_deadline:
    .space 4

    .section .text
    .align 4

    .global music_trampoline
music_trampoline:
    l.movhi r3, hi(music_flag)
    l.ori   r3, r3, lo(music_flag)
    l.addi  r4, r0, 1
    l.sw    0(r3), r4
    l.addi  r3, r0, 14
    l.addi  r4, r0, 4
    l.j     denver_app_switch
    l.nop   0

    .global stub_game_dispatcher
stub_game_dispatcher:
    l.movhi r3, hi(music_flag)
    l.ori   r3, r3, lo(music_flag)
    l.lwz   r4, 0(r3)
    l.sfeqi r4, 1
    l.bf    .Lrun_lyra
    l.nop   0
    l.sfeqi r4, 3
    l.bnf   .Lrun_snake
    l.nop   0

.Lrun_lyra:
    # Store launch mode (1 = Music/Menu, 3 = Audiobook/Ebook) at 0x0207E19C.
    l.movhi r5, 0x0207
    l.ori   r5, r5, 0xe19c
    l.sw    0(r5), r4
    # Mark the Lyra launch for the post-game callback.
    l.addi  r4, r0, 2
    l.sw    0(r3), r4
    l.jal   denver_game_entry
    l.nop   0
    l.j     denver_game4_epilogue
    l.nop   0

.Lrun_snake:
    # Original 4 instructions of Snake at 0x0201ca8c:
    l.movhi r3, 0x1
    l.addi  r4, r0, 32
    l.ori   r3, r3, 0x2c00
    l.jal   denver_malloc
    l.nop   0
    l.j     denver_game4_resume
    l.nop   0

    .global denver_game_entry
denver_game_entry:
    l.addi  r1, r1, -20
    l.sw    0(r1), r9
    l.sw    4(r1), r16
    l.sw    8(r1), r18
    l.sw    12(r1), r20

    # 1. Allocate loader buffer (LOADER_BYTES, 64-byte aligned)
    l.ori   r3, r0, LOADER_BYTES
    l.addi  r4, r0, 64
    l.jal   denver_malloc
    l.nop   0
    l.sfeqi r11, 0
    l.bf    .Lentry_done
    l.nop   0
    l.or    r16, r11, r11

    # 2. SPI read loop (read LOADER_BYTES from 0x739000 in 512-byte blocks)
    l.addi  r18, r0, 0
    l.movhi r20, 0x73
    l.ori   r20, r20, 0x9000

.Lread_loop:
    l.add   r3, r20, r18
    l.add   r4, r16, r18
    l.addi  r5, r0, 512
    l.jal   denver_spi_read
    l.nop   0
    l.sfnei r11, 0
    l.bf    .Lcleanup
    l.nop   0
    l.addi  r18, r18, 512
    l.sfeqi r18, LOADER_BYTES
    l.bnf   .Lread_loop
    l.nop   0

    # 3. Verify digest
    l.movhi r19, 0x811c
    l.ori   r19, r19, 0x9dc5     # 2166136261
    l.movhi r21, 0x0100
    l.ori   r21, r21, 0x0193     # 16777619
    l.addi  r18, r0, 0

.Lhash_loop:
    l.add   r3, r16, r18
    l.lbz   r3, 0(r3)
    l.xor   r19, r19, r3
    l.mul   r19, r19, r21
    l.addi  r18, r18, 1
    l.sfeqi r18, LOADER_BYTES
    l.bnf   .Lhash_loop
    l.nop   0

    l.movhi r3, hi(LOADER_DIGEST)
    l.ori   r3, r3, lo(LOADER_DIGEST)
    l.sfne  r19, r3
    l.bf    .Lcleanup
    l.nop   0

    # 4. Cache sync
    l.or    r3, r16, r16
    l.ori   r4, r0, LOADER_BYTES
    l.jal   denver_dcache_sync
    l.nop   0

    l.or    r3, r16, r16
    l.ori   r4, r0, LOADER_BYTES
    l.jal   denver_icache_sync
    l.nop   0

    # 5. Call loader
    l.jalr  r16
    l.nop   0

.Lcleanup:
    l.or    r3, r16, r16
    l.jal   denver_free
    l.nop   0

.Lentry_done:
    l.lwz   r9,  0(r1)
    l.lwz   r16, 4(r1)
    l.lwz   r18, 8(r1)
    l.lwz   r20, 12(r1)
    l.addi  r1, r1, 20
    l.jr    r9
    l.nop   0


    .global lyra_post_game
lyra_post_game:
    l.movhi r3, hi(music_flag)
    l.ori   r3, r3, lo(music_flag)
    l.lwz   r4, 0(r3)
    l.sfeqi r4, 2
    l.bnf   .Lstock_post_game
    l.nop   0

    # The stock pre-game callback allocated a background buffer for Game 4.
    # Use the stock visual cleanup without Game Over, then free the buffer.
    l.sw    0(r3), r0
    l.addi  r1, r1, -8
    l.sw    4(r1), r9
    l.addi  r3, r0, 2   # Theme patch selects reset-only cleanup.
    l.jal   denver_game_display_cleanup
    l.nop   0
    l.movhi r4, hi(game_background)
    l.ori   r4, r4, lo(game_background)
    l.lwz   r3, 0(r4)
    l.sw    0(r4), r0
    l.sfeqi r3, 0
    l.bf    .Larm_back_handoff
    l.nop   0
    l.jal   denver_free
    l.nop   0
.Larm_back_handoff:
    l.movhi r3, hi(denver_tick_counter)
    l.ori   r3, r3, lo(denver_tick_counter)
    l.lwz   r4, 0(r3)
    l.addi  r4, r4, BACK_HANDOFF_MS
    l.movhi r3, hi(back_handoff_deadline)
    l.ori   r3, r3, lo(back_handoff_deadline)
    l.sw    0(r3), r4
    l.lwz   r9, 4(r1)
    l.addi  r1, r1, 8
    l.jr    r9
    l.nop   0
.Lstock_post_game:
    l.j     denver_stock_post_game
    l.nop   0

    # Stock has already dequeued an event and checked its status. Preserve
    # its event ID extraction and bypass dispatch for stale Back events only.
    .global lyra_filter_stock_back
lyra_filter_stock_back:
    l.andi  r2, r11, 0xffff
    l.movhi r5, hi(back_handoff_deadline)
    l.ori   r5, r5, lo(back_handoff_deadline)
    l.lwz   r6, 0(r5)
    l.sfeqi r6, 0
    l.bf    .Lstock_input
    l.nop   0
    l.movhi r7, hi(denver_tick_counter)
    l.ori   r7, r7, lo(denver_tick_counter)
    l.lwz   r7, 0(r7)
    l.sub   r6, r6, r7
    l.sfgtui r6, BACK_HANDOFF_MS
    l.bnf   .Lcheck_back
    l.nop   0
    l.sw    0(r5), r0
.Lstock_input:
    l.j     denver_input_dispatch
    l.nop   0
.Lcheck_back:
    # Stock touch processing emits 30 on release and 31 on a long press.
    l.addi  r7, r2, -30
    l.sfgtui r7, 1
    l.bf    .Lstock_input
    l.nop   0
    l.j     denver_input_done
    l.nop   0

    .global audiobook_trampoline
audiobook_trampoline:
    l.movhi r3, hi(music_flag)
    l.ori   r3, r3, lo(music_flag)
    l.addi  r4, r0, 3
    l.sw    0(r3), r4
    l.addi  r3, r0, 14
    l.addi  r4, r0, 4
    l.j     denver_app_switch
    l.nop   0

    # Skip Snake's dark-grey (Y=0x28) LCD wipe when launching Lyra Music/Audiobook.
    .global maybe_clear_game4_bg
maybe_clear_game4_bg:
    l.movhi r4, hi(music_flag)
    l.ori   r4, r4, lo(music_flag)
    l.lwz   r4, 0(r4)
    l.sfnei r4, 0
    l.bf    .Lskip_grey_clear
    l.nop   0
    l.j     denver_stock_clear_bg
    l.nop   0
.Lskip_grey_clear:
    l.jr    r9
    l.nop   0
