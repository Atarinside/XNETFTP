| XNETFTP - bit planes to pixels for one 16-pixel-wide tile (VNC server).
| Copyright (c) 2026 Haltero / Abstract.  MIT licence, see LICENSE.
|
| void p2c_tile(const unsigned char *src, long bpl, long planes, long h,
|               unsigned char *dst)
|
| src: first plane word of the tile's top line, bpl: bytes per screen line,
| planes: 1 to 8, h: lines (1 to 16), dst: 16 bytes per line, one colour
| index per pixel.  68000 code.  The inner loop is short enough to stay in
| the 256-byte instruction cache of the 68030: on a Falcon in 256 colours
| the screen memory is shared with the video and every fetch is slow.
|
| For each line, the plane words are read from the last plane to the first;
| four 32-bit accumulators (4 pixels each) are doubled, then each 4-bit
| group of the word adds its pixels from table N4 (4 bits -> 4 bytes 0/1).

	.text
	.even
	.globl	_p2c_tile
_p2c_tile:
	movem.l	d2-d7/a2-a5,-(sp)
	move.l	44(sp),a0		| src
	move.l	48(sp),d6		| bpl
	move.l	52(sp),a4		| planes
	move.l	56(sp),d7		| h
	move.l	60(sp),a1		| dst
	lea	N4(pc),a2
	add.l	a4,a4			| bytes of plane words for 16 pixels
	tst.l	d7
	ble.s	done
row:
	moveq	#0,d0
	moveq	#0,d1
	moveq	#0,d2
	moveq	#0,d3
	lea	0(a0,a4.l),a5		| after the last plane word
plane:
	move.w	-(a5),d4
	add.l	d0,d0
	add.l	d1,d1
	add.l	d2,d2
	add.l	d3,d3
	move.w	d4,d5			| bits 15-12: pixels 0-3
	lsr.w	#8,d5
	lsr.w	#2,d5
	and.w	#0x3c,d5
	or.l	0(a2,d5.w),d0
	move.w	d4,d5			| bits 11-8: pixels 4-7
	lsr.w	#6,d5
	and.w	#0x3c,d5
	or.l	0(a2,d5.w),d1
	move.w	d4,d5			| bits 7-4: pixels 8-11
	lsr.w	#2,d5
	and.w	#0x3c,d5
	or.l	0(a2,d5.w),d2
	lsl.w	#2,d4			| bits 3-0: pixels 12-15
	and.w	#0x3c,d4
	or.l	0(a2,d4.w),d3
	cmp.l	a0,a5
	bne.s	plane
	movem.l	d0-d3,(a1)
	lea	16(a1),a1
	add.l	d6,a0
	subq.l	#1,d7
	bne.s	row
done:
	movem.l	(sp)+,d2-d7/a2-a5
	rts

	.even
N4:	.long	0x00000000,0x00000001,0x00000100,0x00000101
	.long	0x00010000,0x00010001,0x00010100,0x00010101
	.long	0x01000000,0x01000001,0x01000100,0x01000101
	.long	0x01010000,0x01010001,0x01010100,0x01010101
