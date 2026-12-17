#!/usr/bin/env python3
"""Generates the tiny hand-assembled DOS programs the input gate runs from
the test CD - machine-visible consumers for inputs nothing at the DOS prompt
would otherwise read:

  JOYTEST.COM   busy-loop: IN AL,201h (game port), mask the button bits,
                write them to text video memory at B800:0000. Joystick
                buttons change the screen, so the video digest sees them.
  JOYAXIS.COM   busy-loop: fires the game port's one-shots (OUT 201h) and
                counts the reads until each of the four axis bits drops,
                then writes the four counts to B800:0000. The sticks' analog
                positions change the screen.
  BADSTEST.COM  reads A: cylinder 0, head 0, sector 1 through INT 13h AH=02h
                and writes AH, CF and whether the boot signature 55 AA arrived
                to the IACA at 0000:04F0 and to B800:0000.
  MOUSETEST.COM INT 33h reset, then busy-loop: INT 33h AX=3 (buttons and
                position), write BL/CL/DL to B800:0000. Mouse movement and
                buttons change the screen.
  POSTEST.COM   INT 33h fn 3 like MOUSETEST, but stores the WHOLE position
                (CX, DX) in the IACA at 0000:04F0, so a run can be asked where
                the DOS cursor is as a number.
  VMWTEST.COM   asks the VMware absolute pointer (port 5658h) for absolute
                mode, then busy-loops reading the cursor position off it and
                stores x, y and the buttons in the IACA at 0000:04F0 - the
                16 bytes IBM reserved for programs to talk to each other and
                DOS never touches - so a run can be asked what position the
                GUEST saw, not only whether the screen changed. It writes the
                low bytes to B800:0000 as well, so the video digest moves too.
  FPUXTEST.COM  counts the coprocessor's exceptions: #NM for an MMX and an
                x87 instruction run with CR0.TS set, and IRQ 13 for an
                unmasked x87 divide by zero, in the IACA at 0000:04F0.

  DPBTEST.COM   asks DOS INT 21h AH=1Ch for the media ID of A: and C: and
                writes A_media and C_media to 0000:04F0..04F1 and B800:0000.

usage: gen-testcom.py <out-dir>
"""
import os
import sys

outdir = sys.argv[1]

JOYTEST = bytes([
    0xB8, 0x00, 0xB8,        # mov ax, 0xB800
    0x8E, 0xC0,              # mov es, ax
    0x31, 0xFF,              # xor di, di
    0xBA, 0x01, 0x02,        # mov dx, 0x201
    # loop:
    0xEC,                    # in al, dx
    0x24, 0xF0,              # and al, 0xF0      (button bits only)
    0x26, 0x88, 0x05,        # mov es:[di], al
    0xB0, 0x07,              # mov al, 7
    0x26, 0x88, 0x45, 0x01,  # mov es:[di+1], al
    0xEB, 0xF2,              # jmp loop
])

MOUSETEST = bytes([
    0xB8, 0x00, 0x00,        # mov ax, 0        (mouse driver reset/detect)
    0xCD, 0x33,              # int 33h
    0xB8, 0x00, 0xB8,        # mov ax, 0xB800
    0x8E, 0xC0,              # mov es, ax
    # loop:
    0xB8, 0x03, 0x00,        # mov ax, 3        (buttons + position)
    0xCD, 0x33,              # int 33h          -> BX buttons, CX x, DX y
    0x31, 0xFF,              # xor di, di
    0x26, 0x88, 0x1D,        # mov es:[di], bl
    0xB0, 0x07,              # mov al, 7
    0x26, 0x88, 0x45, 0x01,  # mov es:[di+1], al
    0x26, 0x88, 0x4D, 0x02,  # mov es:[di+2], cl
    0x26, 0x88, 0x45, 0x03,  # mov es:[di+3], al
    0x26, 0x88, 0x55, 0x04,  # mov es:[di+4], dl
    0x26, 0x88, 0x45, 0x05,  # mov es:[di+5], al
    0xEB, 0xDE,              # jmp loop
])

# The VMware backdoor: EAX carries the magic, CX the command, DX the port, and
# the answer comes back in EAX/EBX/ECX (buttons, x, y). Absolute mode has to be
# asked for first - until a guest asks, the emulator keeps feeding the PS/2
# stream and this reads whatever the port happens to hold.
VMWTEST = bytes([
    0x66, 0xB8, 0x68, 0x58, 0x4D, 0x56,  # mov eax, 564D5868h   (VMWARE_MAGIC)
    0x66, 0xBB, 0x52, 0x41, 0x42, 0x53,  # mov ebx, 53424152h   (ABSPOINTER_ABSOLUTE)
    0x66, 0xB9, 0x29, 0x00, 0x00, 0x00,  # mov ecx, 41          (ABSPOINTER_COMMAND)
    0xBA, 0x58, 0x56,                    # mov dx, 5658h
    0x66, 0xED,                          # in eax, dx
    0x31, 0xC0,                          # xor ax, ax
    0x8E, 0xC0,                          # mov es, ax           (ES = 0, for the IACA)
    0xB8, 0x00, 0xB8,                    # mov ax, 0B800h
    0x8E, 0xD8,                          # mov ds, ax           (DS = text screen)
    0xBF, 0xF0, 0x04,                    # mov di, 04F0h        (the IACA)
    0x31, 0xF6,                          # xor si, si
    # loop:
    0x66, 0xB8, 0x68, 0x58, 0x4D, 0x56,  # mov eax, 564D5868h
    0x66, 0xB9, 0x27, 0x00, 0x00, 0x00,  # mov ecx, 39          (ABSPOINTER_DATA)
    0xBA, 0x58, 0x56,                    # mov dx, 5658h
    0x66, 0xED,                          # in eax, dx           -> AL buttons, BX x, CX y
    0x26, 0x88, 0x45, 0x04,              # mov es:[di+4], al
    0x26, 0x89, 0x1D,                    # mov es:[di], bx
    0x26, 0x89, 0x4D, 0x02,              # mov es:[di+2], cx
    0x88, 0x1C,                          # mov [si], bl         (and onto the screen)
    0x88, 0x4C, 0x02,                    # mov [si+2], cl
    0xB0, 0x07,                          # mov al, 7
    0x88, 0x44, 0x01,                    # mov [si+1], al
    0x88, 0x44, 0x03,                    # mov [si+3], al
    0xEB, 0xD5,                          # jmp loop
])

# The INT 33h cursor as a NUMBER, not as pixels on a screen: the same fn 03h
# MOUSETEST polls, but the full CX/DX stored in the IACA, so a run can be asked
# where the DOS cursor actually is and the answer checked against a position
# worked out independently of the core.
POSTEST = bytes([
    0xB8, 0x00, 0x00,        # mov ax, 0            (reset/detect)
    0xCD, 0x33,              # int 33h
    0x31, 0xC0,              # xor ax, ax
    0x8E, 0xC0,              # mov es, ax           (ES = 0, for the IACA)
    0xBF, 0xF0, 0x04,        # mov di, 04F0h
    # loop:
    0xB8, 0x03, 0x00,        # mov ax, 3            (buttons + position)
    0xCD, 0x33,              # int 33h              -> BX buttons, CX x, DX y
    0x26, 0x89, 0x0D,        # mov es:[di], cx
    0x26, 0x89, 0x55, 0x02,  # mov es:[di+2], dx
    0x26, 0x88, 0x5D, 0x04,  # mov es:[di+4], bl
    0xEB, 0xEE,              # jmp loop
])

# POSTEST, but it switches to 40-column text first (INT 10h AX=0001), which
# halves the mouse's screen range from 640 to 320. The same absolute position
# must then land on the same FRACTION of the screen and therefore half the
# pixel - which is the whole point of a position that is not a fixed number.
MODETEST = bytes([
    0xB8, 0x01, 0x00,        # mov ax, 0001h        (40x25 text)
    0xCD, 0x10,              # int 10h
    0xB8, 0x00, 0x00,        # mov ax, 0
    0xCD, 0x33,              # int 33h              (reset, after the mode set)
    0x31, 0xC0,              # xor ax, ax
    0x8E, 0xC0,              # mov es, ax
    0xBF, 0xF0, 0x04,        # mov di, 04F0h
    # loop:
    0xB8, 0x03, 0x00,        # mov ax, 3
    0xCD, 0x33,              # int 33h
    0x26, 0x89, 0x0D,        # mov es:[di], cx
    0x26, 0x89, 0x55, 0x02,  # mov es:[di+2], dx
    0x26, 0x88, 0x5D, 0x04,  # mov es:[di+4], bl
    0xEB, 0xEE,              # jmp loop
])

# The MICKEYS, accumulated: INT 33h fn 0Bh returns the motion counters and
# clears them, so a polling loop that adds them up in the IACA reports the
# total relative movement the machine was told about. That is the number a
# position and a speed must AGREE on - a position moved ten pixels and a speed
# of ten pixels are the same movement, and if the position path differenced its
# wire instead of its pixels they would differ by about a hundredfold.
MICKTEST = bytes([
    0xB8, 0x00, 0x00,              # mov ax, 0
    0xCD, 0x33,                    # int 33h
    0x31, 0xC0,                    # xor ax, ax
    0x8E, 0xC0,                    # mov es, ax
    0xBF, 0xF0, 0x04,              # mov di, 04F0h
    0x26, 0xC7, 0x05, 0x00, 0x00,  # mov word es:[di], 0
    0x26, 0xC7, 0x45, 0x02, 0x00, 0x00,  # mov word es:[di+2], 0
    # loop:
    0xB8, 0x0B, 0x00,              # mov ax, 0Bh      (read motion counters)
    0xCD, 0x33,                    # int 33h          -> CX dx, DX dy
    0x26, 0x01, 0x0D,              # add es:[di], cx
    0x26, 0x01, 0x55, 0x02,        # add es:[di+2], dx
    0xEB, 0xF2,                    # jmp loop
])

# MICKTEST across a mode change (chimera#176): the INT 33h range halves when
# 40-column text is set, under a position the frontend holds still. Nothing
# moved, so the counters must read nothing - a driver that differences pixels
# of the old range against pixels of the new one counts the change as motion.
MODEMICK = bytes([
    0xB8, 0x00, 0x00,              # mov ax, 0
    0xCD, 0x33,                    # int 33h          (reset: 80 columns, 640x200)
    0x31, 0xC0,                    # xor ax, ax
    0x8E, 0xC0,                    # mov es, ax
    0xBF, 0xF0, 0x04,              # mov di, 04F0h
    0x26, 0xC7, 0x05, 0x00, 0x00,  # mov word es:[di], 0
    0x26, 0xC7, 0x45, 0x02, 0x00, 0x00,  # mov word es:[di+2], 0
    0xB8, 0x01, 0x00,              # mov ax, 0001h    (40x25 text: 320x200)
    0xCD, 0x10,                    # int 10h
    # loop:
    0xB8, 0x0B, 0x00,              # mov ax, 0Bh      (read motion counters)
    0xCD, 0x33,                    # int 33h          -> CX dx, DX dy
    0x26, 0x01, 0x0D,              # add es:[di], cx
    0x26, 0x01, 0x55, 0x02,        # add es:[di+2], dx
    0xEB, 0xF2,                    # jmp loop
])

# The Chimera pointer port (chimera#135): a word read of 5666h is "CP", a dword
# read of 5664h is X << 16 | Y on the 0..65535 plane. Stored at 0:04F0 (the
# signature) and 0:04F2 (the position), over and over.
PORTTEST = bytes([
    0x31, 0xC0,                    # xor ax, ax
    0x8E, 0xC0,                    # mov es, ax
    0xBF, 0xF0, 0x04,              # mov di, 04F0h
    # loop:
    0xBA, 0x66, 0x56,              # mov dx, 5666h
    0xED,                          # in ax, dx        (the signature)
    0x26, 0x89, 0x05,              # mov es:[di], ax
    0xBA, 0x64, 0x56,              # mov dx, 5664h
    0x66, 0xED,                    # in eax, dx       (the position)
    0x66, 0x26, 0x89, 0x45, 0x02,  # mov es:[di+2], eax
    0xEB, 0xED,                    # jmp loop
])

# MICKTEST, reading the pointer port as it goes: a guest that reads the
# position places its own pointer, so a moved position must reach it as no
# relative motion at all (where MICKTEST, which never reads it, counts some).
PORTMICK = bytes([
    0xB8, 0x00, 0x00,              # mov ax, 0
    0xCD, 0x33,                    # int 33h
    0x31, 0xC0,                    # xor ax, ax
    0x8E, 0xC0,                    # mov es, ax
    0xBF, 0xF0, 0x04,              # mov di, 04F0h
    0x26, 0xC7, 0x05, 0x00, 0x00,  # mov word es:[di], 0
    0x26, 0xC7, 0x45, 0x02, 0x00, 0x00,  # mov word es:[di+2], 0
    # loop:
    0xBA, 0x64, 0x56,              # mov dx, 5664h
    0x66, 0xED,                    # in eax, dx       (a reader of the position)
    0xB8, 0x0B, 0x00,              # mov ax, 0Bh      (read motion counters)
    0xCD, 0x33,                    # int 33h          -> CX dx, DX dy
    0x26, 0x01, 0x0D,              # add es:[di], cx
    0x26, 0x01, 0x55, 0x02,        # add es:[di+2], dx
    0xEB, 0xED,                    # jmp loop
])

# The coprocessor's exceptions (chimera#780), seen by a DOS program: #NM
# (INT 07h) for an MMX and for an x87 instruction run while CR0.TS is set - the
# way Windows 9x hands the FPU and MMX registers from one program to another -
# and IRQ 13 (INT 75h) for an x87 divide by zero the program unmasked. Each
# handler counts; the counts go to the IACA at 0000:04F0 (MMX #NM, x87 #NM,
# IRQ 13, then A5h at the end) and the word MOVD put in MM0, read back after
# the #NM, to 04F4. Needs an MMX processor (cpuType pentium_mmx).
FPUXTEST = bytes([
    0x31, 0xC0,                          # xor ax, ax
    0x8E, 0xC0,                          # mov es, ax           (vectors and IACA)
    0xBF, 0xF0, 0x04,                    # mov di, 04F0h
    0xB9, 0x08, 0x00,                    # mov cx, 8
    0xF3, 0xAB,                          # rep stosw            (clear 0:04F0..04FF)
    0xFA,                                # cli
    0x26, 0xC7, 0x06, 0x1C, 0x00, 0x9C, 0x01,  # mov word es:[07h*4], nm_handler
    0x26, 0x8C, 0x0E, 0x1E, 0x00,        # mov es:[07h*4+2], cs
    0x26, 0xC7, 0x06, 0xD4, 0x01, 0xA4, 0x01,  # mov word es:[75h*4], mf_handler
    0x26, 0x8C, 0x0E, 0xD6, 0x01,        # mov es:[75h*4+2], cs
    0xE4, 0xA1,                          # in al, 0A1h
    0x24, 0xDF,                          # and al, 0DFh         (unmask IRQ 13)
    0xE6, 0xA1,                          # out 0A1h, al
    0xE4, 0x21,                          # in al, 21h
    0x24, 0xFB,                          # and al, 0FBh         (and the cascade)
    0xE6, 0x21,                          # out 21h, al
    0xFB,                                # sti
    0xDB, 0xE3,                          # fninit
    # 1: MMX with TS set
    0x0F, 0x01, 0xE0,                    # smsw ax
    0x83, 0xC8, 0x08,                    # or ax, 8
    0x0F, 0x01, 0xF0,                    # lmsw ax              (CR0.TS = 1)
    0x66, 0xB8, 0x5A, 0x5A, 0x00, 0x00,  # mov eax, 5A5Ah
    0x0F, 0x6E, 0xC0,                    # movd mm0, eax        (#NM, then again)
    0x0F, 0x7E, 0xC3,                    # movd ebx, mm0
    0x0F, 0x77,                          # emms
    0x0F, 0x06,                          # clts
    0x2E, 0xA0, 0xBA, 0x01,              # mov al, cs:[nmhits]
    0x26, 0xA2, 0xF0, 0x04,              # mov es:[04F0h], al
    0x26, 0x89, 0x1E, 0xF4, 0x04,        # mov es:[04F4h], bx
    0x2E, 0xC6, 0x06, 0xBA, 0x01, 0x00,  # mov byte cs:[nmhits], 0
    # 2: x87 with TS set
    0x0F, 0x01, 0xE0,                    # smsw ax
    0x83, 0xC8, 0x08,                    # or ax, 8
    0x0F, 0x01, 0xF0,                    # lmsw ax              (CR0.TS = 1)
    0xD9, 0xE8,                          # fld1                 (#NM, then again)
    0xDD, 0xD8,                          # fstp st0
    0x0F, 0x06,                          # clts
    0x2E, 0xA0, 0xBA, 0x01,              # mov al, cs:[nmhits]
    0x26, 0xA2, 0xF1, 0x04,              # mov es:[04F1h], al
    # 3: an unmasked divide by zero
    0xDB, 0xE3,                          # fninit
    0x2E, 0xD9, 0x2E, 0xB8, 0x01,        # fldcw cs:[cw]        (ZM unmasked)
    0xD9, 0xE8,                          # fld1
    0xD9, 0xEE,                          # fldz
    0xDE, 0xF9,                          # fdivp st1, st0       (1 / 0)
    0x9B,                                # fwait
    0xB9, 0xD0, 0x07,                    # mov cx, 2000
    0xE2, 0xFE,                          # spin: loop spin
    0xDB, 0xE3,                          # fninit
    0x2E, 0xA0, 0xBB, 0x01,              # mov al, cs:[mfhits]
    0x26, 0xA2, 0xF2, 0x04,              # mov es:[04F2h], al
    0x26, 0xC6, 0x06, 0xF3, 0x04, 0xA5,  # mov byte es:[04F3h], 0A5h
    0xEB, 0xFE,                          # done: jmp done
    # nm_handler (019Ch): count, clear TS, run the instruction again
    0x2E, 0xFE, 0x06, 0xBA, 0x01,        # inc byte cs:[nmhits]
    0x0F, 0x06,                          # clts
    0xCF,                                # iret
    # mf_handler (01A4h): count, clear the exception, end the interrupt
    0x50,                                # push ax
    0x2E, 0xFE, 0x06, 0xBB, 0x01,        # inc byte cs:[mfhits]
    0xDB, 0xE2,                          # fnclex
    0x30, 0xC0,                          # xor al, al
    0xE6, 0xF0,                          # out 0F0h, al         (coprocessor busy latch)
    0xB0, 0x20,                          # mov al, 20h
    0xE6, 0xA0,                          # out 0A0h, al         (EOI, slave)
    0xE6, 0x20,                          # out 20h, al          (EOI, master)
    0x58,                                # pop ax
    0xCF,                                # iret
    0x7B, 0x03,                          # cw (01B8h): 037Fh with ZM cleared
    0x00,                                # nmhits (01BAh)
    0x00,                                # mfhits (01BBh)
])

JOYAXIS = bytes([
    0xB8, 0x00, 0xB8,        # mov ax, 0xB800
    0x8E, 0xC0,              # mov es, ax
    0xBA, 0x01, 0x02,        # mov dx, 0x201
    # top (08h):
    0xEE,                    # out dx, al        (fire the one-shots)
    0x31, 0xC9,              # xor cx, cx        (stick 1 X)
    0x31, 0xDB,              # xor bx, bx        (stick 1 Y)
    0x31, 0xED,              # xor bp, bp        (stick 2 X)
    0x31, 0xFF,              # xor di, di        (stick 2 Y)
    0xBE, 0xFF, 0xFF,        # mov si, 0xFFFF    (at most this many reads)
    # poll (14h):
    0xEC,                    # in al, dx
    0xA8, 0x01, 0x74, 0x01, 0x41,  # test al, 1 / jz +1 / inc cx
    0xA8, 0x02, 0x74, 0x01, 0x43,  # test al, 2 / jz +1 / inc bx
    0xA8, 0x04, 0x74, 0x01, 0x45,  # test al, 4 / jz +1 / inc bp
    0xA8, 0x08, 0x74, 0x01, 0x47,  # test al, 8 / jz +1 / inc di
    0xA8, 0x0F,              # test al, 0x0F
    0x74, 0x03,              # jz done (30h)
    0x4E,                    # dec si
    0x75, 0xE4,              # jnz poll
    # done (30h):
    0x26, 0x89, 0x0E, 0x00, 0x00,  # mov es:[0], cx
    0x26, 0x89, 0x1E, 0x02, 0x00,  # mov es:[2], bx
    0x26, 0x89, 0x2E, 0x04, 0x00,  # mov es:[4], bp
    0x26, 0x89, 0x3E, 0x06, 0x00,  # mov es:[6], di
    0xEB, 0xC2,              # jmp top
])
assert len(JOYAXIS) == 0x46

BADSTEST = bytes([
    # retry (00h):
    0xB8, 0x01, 0x02,              # mov ax, 0201h      (read 1 sector)
    0xB9, 0x01, 0x00,              # mov cx, 0001h      (cyl 0, sector 1)
    0xBA, 0x00, 0x00,              # mov dx, 0000h      (head 0, drive A:)
    0xBB, 0x00, 0x02,              # mov bx, 0200h      (ES:BX = CS:0200h)
    0xCD, 0x13,                    # int 13h
    0x73, 0x05,                    # jnc ok_read (+5 -> 15h)
    0x80, 0xFC, 0x06,              # cmp ah, 06h        (disk changed?)
    0x74, 0xEB,                    # je retry (-21 -> 00h)
    # ok_read (15h):
    0x9C,                          # pushf
    0x5A,                          # pop dx             (DL & 1 = CF)
    0x88, 0xE3,                    # mov bl, ah         (BL = AH)
    0x80, 0xE2, 0x01,              # and dl, 1          (DL = CF: 0 or 1)
    0xB7, 0x00,                    # mov bh, 0          (BH = sig_ok: 0 or 1)
    0x81, 0x3E, 0xFE, 0x03, 0x55, 0xAA,  # cmp word ptr ds:[03FEh], 0AA55h
    0x75, 0x02,                    # jne +2
    0xB7, 0x01,                    # mov bh, 1
    # store BL (AH), DL (CF), BH (sig_ok) in IACA 0000:04F0h
    0x31, 0xC0,                    # xor ax, ax
    0x8E, 0xC0,                    # mov es, ax
    0x26, 0x88, 0x1E, 0xF0, 0x04,  # mov es:[04F0h], bl
    0x26, 0x88, 0x16, 0xF1, 0x04,  # mov es:[04F1h], dl
    0x26, 0x88, 0x3E, 0xF2, 0x04,  # mov es:[04F2h], bh
    # and on text screen B800:0000h so videoHash sees it
    0xB8, 0x00, 0xB8,              # mov ax, 0B800h
    0x8E, 0xC0,                    # mov es, ax
    0xB4, 0x07,                    # mov ah, 07h
    0x88, 0xD8,                    # mov al, bl
    0x26, 0xA3, 0x00, 0x00,        # mov es:[0], ax
    0x88, 0xD0,                    # mov al, dl
    0x26, 0xA3, 0x02, 0x00,        # mov es:[2], ax
    0x88, 0xF8,                    # mov al, bh
    0x26, 0xA3, 0x04, 0x00,        # mov es:[4], ax
    0xEB, 0xFE,                    # jmp $
])

DPBTEST = bytes([
    0x31, 0xC0,                    # xor ax, ax
    0x8E, 0xC0,                    # mov es, ax          (0000:04F0h)
    0xB8, 0x00, 0x1C,              # mov ax, 1C00h
    0xB2, 0x01,                    # mov dl, 01h         (A:)
    0xCD, 0x21,                    # int 21h             -> DS:BX = &A_media
    0x8A, 0x07,                    # mov al, [bx]
    0x26, 0xA2, 0xF0, 0x04,        # mov es:[04F0h], al
    0xB8, 0x00, 0x1C,              # mov ax, 1C00h
    0xB2, 0x03,                    # mov dl, 03h         (C:)
    0xCD, 0x21,                    # int 21h             -> DS:BX = &C_media
    0x8A, 0x07,                    # mov al, [bx]
    0x26, 0xA2, 0xF1, 0x04,        # mov es:[04F1h], al
    0x26, 0x8A, 0x1E, 0xF0, 0x04,  # mov bl, es:[04F0h]
    0x26, 0x8A, 0x3E, 0xF1, 0x04,  # mov bh, es:[04F1h]
    0xB8, 0x00, 0xB8,              # mov ax, 0B800h
    0x8E, 0xC0,                    # mov es, ax
    0xB4, 0x07,                    # mov ah, 07h
    0x88, 0xD8,                    # mov al, bl
    0x26, 0xA3, 0x00, 0x00,        # mov es:[0], ax
    0x88, 0xF8,                    # mov al, bh
    0x26, 0xA3, 0x02, 0x00,        # mov es:[2], ax
    0xEB, 0xFE,                    # jmp $
])

os.makedirs(outdir, exist_ok=True)
for name, data in (('JOYTEST.COM', JOYTEST), ('JOYAXIS.COM', JOYAXIS), ('MOUSETEST.COM', MOUSETEST),
                   ('VMWTEST.COM', VMWTEST), ('POSTEST.COM', POSTEST),
                   ('MODETEST.COM', MODETEST), ('MICKTEST.COM', MICKTEST),
                   ('MODEMICK.COM', MODEMICK), ('PORTTEST.COM', PORTTEST),
                   ('PORTMICK.COM', PORTMICK), ('FPUXTEST.COM', FPUXTEST),
                   ('BADSTEST.COM', BADSTEST), ('DPBTEST.COM', DPBTEST)):
    open(os.path.join(outdir, name), 'wb').write(data)
    print(f'{name}: {len(data)} bytes')
