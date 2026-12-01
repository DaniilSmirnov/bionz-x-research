/* ConPutWriteStill interposition for WiFiSync.
 *
 * The SMOD hook replaces the first 12 bytes of MprMonCtrl::ConPutWriteStill
 * (ILCE-6400 2.00 live libmpr.so +0x00869D24; public-updater 8.2.5.7 libmpr.so
 * +0x008791A4; same prologue `2de9f041 0d46 00af 0446 4049`) with a 12-byte
 * Thumb jump.
 *
 *   +0  push.w {r4,r5,r6,r7,r8,lr}
 *   +4  mov    r5, r1
 *   +6  add    r7, sp, #0
 *   +8  mov    r4, r0
 *   +a  ldr    r1, [pc, #0x100]  (file word at +0x10c: 0x00b1b624, 8.2.5.7: 0x00b2d17c)
 *   +c  mov    r8, r5            <- resume here (+0x0C)
 *
 * This trampoline saves the caller-saved registers, calls ws_hook_note()
 * (O(1) capture counter + timestamp), replays the overwritten prologue
 * (+0..+b) including the PC-relative literal load, and resumes at +0x0C.
 *
 * The resume literal holds the reference-layout address with the Thumb bit;
 * Mod Loader v2's RLC1 table shifts it by (runtime libmpr base - reference).
 *
 * ws_lit_r1 is the raw file word. In the 8.2.5.7 libmpr.so (DT_TEXTREL) that
 * word carries R_ARM_RELATIVE, so the original instruction loads it plus the
 * libmpr load base, while this trampoline passes the raw value; the 8.2.6.0
 * file was not checked. The 8.2.5.7 callee reads it as a string when the
 * MprMonCtrl byte at [this+8] is non-zero.
 */
.syntax unified
.thumb
.section .text

.balign 4
.global ws_capture_hook
.hidden ws_capture_hook
.thumb_func
ws_capture_hook:
    push    {r0, r1, r2, r3, r12, lr}
    bl      ws_hook_note
    pop     {r0, r1, r2, r3, r12, lr}
    push.w  {r4, r5, r6, r7, r8, lr}
    mov     r5, r1
    add     r7, sp, #0
    mov     r4, r0
    ldr     r1, ws_lit_r1
    ldr.w   pc, ws_resume
.balign 4
#ifdef TARGET_ILCE6400_8257
ws_lit_r1:
    .word   0x00b2d17c        /* raw file word at libmpr +0x008792B0 (relocated at load) */
ws_resume:
    .word   0x079bd1b1        /* libmpr 0x07144000 + 0x008791B0, Thumb bit set */
#else
ws_lit_r1:
    .word   0x00b1b624        /* raw file word at libmpr +0x00869E30 */
ws_resume:
    .word   0x079add31        /* libmpr 0x07144000 + 0x00869D30, Thumb bit set */
#endif

.section .text

/* BLE provisioning (wifisync_ble.h): DILocationService::pvtSeCommonReqWriteEvt
 * in libInfraBluetoothLowEnergy.so (+0x2E7C0 in the ILCE-6400 2.00 build).
 *
 *   +0  push.w {r4-r10, lr}
 *   +4  sub.w  sp, sp, #0x350
 *   +8  mov.w  r9, #0
 *   +c  add    r7, sp, #0       <- resume here
 *
 * ws_ble_note(data, len) gets the write first and returns the resume address
 * (library base + 0x2E7CC, Thumb bit set), which travels in the saved r12
 * slot: the library is found at run time, so no RLC1 word is needed. Six
 * words pushed keep the stack 8-byte aligned for the call. */
.balign 4
.global ws_ble_hook
.hidden ws_ble_hook
.thumb_func
ws_ble_hook:
    push    {r0, r1, r2, r3, r12, lr}
    bl      ws_ble_note
    str     r0, [sp, #16]
    pop     {r0, r1, r2, r3, r12, lr}
    push.w  {r4, r5, r6, r7, r8, r9, r10, lr}
    sub.w   sp, sp, #0x350
    mov.w   r9, #0
    bx      r12

.section .note.GNU-stack,"",%progbits
