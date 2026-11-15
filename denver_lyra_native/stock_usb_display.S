#include "denver_target.h"

#define DISPLAY_TIMEOUT_MS 10000

    # Replaces three no-op USB callbacks. Their dispatch entries point to
    # the equivalent no-op at 0x0200e53c.
    .section .usb_enter,"ax"
    .global lyra_usb_display_enter
lyra_usb_display_enter:
    l.movhi r3, 0x0209
    l.ori   r3, r3, 0xd824
    l.lwz   r4, 3836(r3)        # 0x0209e720 stock millisecond tick
    l.sw    0(r3), r4
    l.addi  r1, r1, -4
    l.sw    0(r1), r9
    l.addi  r5, r0, 1
    l.jal   .Lbacklight
    l.lwz   r9, 0(r1)
    l.addi  r1, r1, 4
    l.movhi r3, 0x0208
    l.ori   r3, r3, 0xc6fc
    l.j     stock_register_usb_events
.Lbacklight:
    l.movhi r4, 0x2000
    l.ori   r4, r4, 4
    l.j     stock_backlight

    .section .usb_tick,"ax"
    .global lyra_usb_display_tick
lyra_usb_display_tick:
    l.addi  r1, r1, -12
    l.sw    0(r1), r9
    l.sw    4(r1), r2
    l.sw    8(r1), r14
    l.movhi r2, 0x0209
    l.ori   r2, r2, 0xd810
    l.lwz   r3, 0(r2)
    l.sfeqi r3, 0
    l.bf    .Lread_mode
    l.jal   stock_usb_tick
.Lread_mode:
    l.movhi r14, 0x020a
    l.ori   r14, r14, 0x10d8
    l.lbz   r3, 3(r14)          # 0 detached, 1 USB power, 2 USB host detected
    l.sfeqi r3, 0
    l.bf    .Ldone
    l.addi  r3, r0, 1
    l.jal   stock_reset_inactivity
    l.lwz   r3, 3856(r2)       # 0x0209e720 stock millisecond tick
    l.lwz   r4, 20(r2)         # 0x0209d824, initialized on USB screen entry
    l.sub   r3, r3, r4
    l.sfgeui r3, DISPLAY_TIMEOUT_MS
    l.bf    .Lblank
    l.lbz   r3, 3(r14)
    l.sfnei r3, 1
    l.bf    .Ldone

    l.addi  r3, r0, 1
    l.addi  r4, r0, 64
    l.jal   stock_gpio_read
    l.sfeqi r11, 0
    l.bf    .Lanimate
    l.lbs   r3, 19(r14)
    l.movhi r4, 0x2000
    l.ori   r4, r4, 0x15
    l.addi  r5, r0, 1
    l.jal   stock_device_ioctl
    l.addi  r3, r0, 155
    l.j     .Ldraw
.Lanimate:
    l.lwz   r3, 16(r2)
    l.sfgtui r3, 9
    l.bnf   .Lframe
    l.addi  r3, r0, 0
.Lframe:
    l.addi  r4, r3, 1
    l.sw    16(r2), r4
    l.slli  r3, r3, 2
    l.movhi r4, 0x0207
    l.ori   r4, r4, 0xb678
    l.add   r3, r3, r4
    l.lwz   r3, 0(r3)
.Ldraw:
    l.jal   stock_draw_resource
    l.j     .Ldone
.Lblank:
    l.addi  r5, r0, 0
    l.jal   .Lbacklight
.Ldone:
    l.addi  r11, r0, 0
    l.lwz   r14, 8(r1)
    l.lwz   r2, 4(r1)
    l.lwz   r9, 0(r1)
    l.addi  r1, r1, 12
    l.jr    r9
