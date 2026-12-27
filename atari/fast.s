| XNETFTP - Internet checksum of an even-aligned block, 68000.
| Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
|
| uint32_t csum_even(const void *p, long bytes): one's complement sum of
| the 16-bit words, folded below 0x20000.  bytes must be even.
        .text
        .globl  _csum_even
_csum_even:
        move.l  4(%sp),%a0
        move.l  8(%sp),%a1
        move.l  %d2,-(%sp)
        moveq   #0,%d0
        moveq   #0,%d2
        move.l  %a1,%d1
        lsr.l   #5,%d1                  | blocks of 32 bytes
        bra.s   2f
1:      .rept   8
        add.l   (%a0)+,%d0
        addx.l  %d2,%d0
        .endr
2:      dbra    %d1,1b
        move.l  %a1,%d1
        and.w   #31,%d1
        lsr.w   #1,%d1
        bra.s   4f
3:      moveq   #0,%d2
        move.w  (%a0)+,%d2
        add.l   %d2,%d0
        moveq   #0,%d2
        addx.l  %d2,%d0
4:      dbra    %d1,3b
        move.l  %d0,%d1                 | fold 32 -> 17 bits
        clr.w   %d1
        swap    %d1
        and.l   #0xffff,%d0
        add.l   %d1,%d0
        move.l  (%sp)+,%d2
        rts
