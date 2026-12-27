| XNETFTP - low level access to the NetUSBee / EtherNEC on the cartridge port.
| Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
|
| The port is read only.  Reading $FA0000 + reg*512 reads a register;
| reading $FB0000 + reg*512 + value*2 writes one.  Register 16 is the
| remote DMA data port of the RTL8019.  The chip answers on the even byte.

        .text
        .globl  _ne_read_block, _ne_write_block, _ne_probe_bus
        .globl  _cache_off, _cache_restore

DATA_RD = 0x00FA0000+16*512
DATA_WR = 0x00FB0000+16*512

| void ne_read_block(uint8_t *dst, long count)
_ne_read_block:
        move.l  4(%sp),%a1
        move.l  8(%sp),%d0
        lea     DATA_RD,%a0
        move.l  %d0,%d1
        lsr.l   #4,%d1
        bra.s   2f
1:      .rept   16
        move.b  (%a0),(%a1)+
        .endr
2:      dbra    %d1,1b
        and.w   #15,%d0
        bra.s   4f
3:      move.b  (%a0),(%a1)+
4:      dbra    %d0,3b
        rts

| void ne_write_block(const uint8_t *src, long count)
_ne_write_block:
        move.l  4(%sp),%a1
        move.l  8(%sp),%d0
        move.l  %d2,-(%sp)
        lea     DATA_WR,%a0
        move.l  %d0,%d1
        lsr.l   #3,%d1
        moveq   #0,%d2
        bra.s   2f
1:      .rept   8
        moveq   #0,%d2
        move.b  (%a1)+,%d2
        add.w   %d2,%d2
        tst.b   0(%a0,%d2.w)
        .endr
2:      dbra    %d1,1b
        and.w   #7,%d0
        bra.s   4f
3:      moveq   #0,%d2
        move.b  (%a1)+,%d2
        add.w   %d2,%d2
        tst.b   0(%a0,%d2.w)
4:      dbra    %d0,3b
        move.l  (%sp)+,%d2
        rts

| long ne_probe_bus(void): 0 if the port can be read, -1 on a bus error
_ne_probe_bus:
        move.l  0x8.w,%a1
        move.l  %sp,%a0
        move.l  #bus_err,0x8.w
        moveq   #0,%d0
        tst.b   0x00FA0000
        nop
        bra.s   9f
bus_err:
        move.l  %a0,%sp
        moveq   #-1,%d0
9:      move.l  %a1,0x8.w
        rts

| 68030 only: the data cache must not remember the card's registers.
| long cache_off(void) returns the old CACR
        .chip   68030
_cache_off:
        movec   %cacr,%d0
        move.l  %d0,%d1
        and.l   #0xFFFFFEFF,%d1         | data cache disabled
        or.l    #0x00000800,%d1         | and cleared
        movec   %d1,%cacr
        rts
| void cache_restore(long cacr)
_cache_restore:
        move.l  4(%sp),%d0
        or.l    #0x00000800,%d0         | start from an empty data cache
        movec   %d0,%cacr
        rts
        .chip   68000
