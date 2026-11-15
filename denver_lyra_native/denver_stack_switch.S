/* r3 = application entry, r4 = top of its private stack, r5 = app argument. */
    .text
    .align 4
    .global denver_call_with_stack
    .type denver_call_with_stack,@function
denver_call_with_stack:
    l.ori  r6,r1,0
    l.addi r1,r4,-16
    l.sw   0(r1),r6
    l.sw   4(r1),r9
    l.ori  r7,r3,0
    l.ori  r3,r5,0
    l.jalr r7
    l.nop
    l.lwz  r9,4(r1)
    l.lwz  r1,0(r1)
    l.jr   r9
    l.nop
    .size denver_call_with_stack, .-denver_call_with_stack
