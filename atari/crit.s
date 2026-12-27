| etv_critic (0x404) hook for the XNETFTP accessory.
|
| When TOS hits a critical disk error (e.g. "drive A: not responding")
| it calls etv_critic from INSIDE a GEMDOS call; the AES handler then
| shows an alert and lets accessories run.  GEMDOS is not re-entrant,
| so the accessory must not call GEMDOS while this handler is active.
| This hook just counts how deep we are inside the handler.

        .text
        .globl  _crit_active
        .globl  _crit_install   | long crit_install(void) - supervisor

        .dc.l   0x58425241              | "XBRA"
        .dc.l   0x584E4654              | "XNFT"
old_critic:
        .dc.l   0
critic_hook:
        addq.w  #1,_crit_active
        move.l  4(sp),-(sp)             | copy (err, drive) arguments
        move.l  old_critic(pc),a0
        jsr     (a0)
        addq.l  #4,sp
        subq.w  #1,_crit_active    | does not touch d0 (return value)
        rts

_crit_install:
        move.l  0x404.w,old_critic
        lea     critic_hook(pc),a0
        move.l  a0,0x404.w
        moveq   #0,d0
        rts

        .data
        .even
_crit_active:
        .dc.w   0
