    .section .text
    .align 4

    .global music_flag
music_flag:
    .word 0

    .global music_trampoline
music_trampoline:
    l.movhi r3, hi(music_flag)
    l.ori   r3, r3, lo(music_flag)
    l.addi  r4, r0, 1
    l.sw    0(r3), r4
    l.addi  r3, r0, 14
    l.addi  r4, r0, 4
    l.j     0x02017444
    l.nop

    .global stub_game_dispatcher
stub_game_dispatcher:
    l.movhi r3, hi(music_flag)
    l.ori   r3, r3, lo(music_flag)
    l.lwz   r4, 0(r3)
    l.sfeqi r4, 1
    l.bnf   .Lrun_snake
    l.nop

    # music_flag is 1: clear and run Lyra
    l.sw    0(r3), r0
    l.jal   denver_game_entry
    l.nop
    l.j     0x0201cb78
    l.nop

.Lrun_snake:
    # Original 4 instructions of Snake at 0x0201ca8c:
    l.movhi r3, 0x1
    l.addi  r4, r0, 32
    l.ori   r3, r3, 0x2c00
    l.jal   0x0204afb4
    l.nop
    l.j     0x0201ca9c
    l.nop
