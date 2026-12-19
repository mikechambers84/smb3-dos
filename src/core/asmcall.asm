; asm_call: run a routine of the 8086 assembly back end (tools/xlat/gen_asm.py)
; from C. Those routines keep A in AL, X in BX, Y in CX and N Z C in the
; flags (in AH at their entry and exit); C keeps them in the globals A, X,
; Y, fN, fZ, fC (fN: bit 7; fZ: 0 when Z is set; fC: 0 or 1). This loads
; the registers from the globals, calls the routine and stores them back.
;
; Two ways in:
;   asm_call_   C: void asm_call(void (*fn)(void)); the far pointer comes
;               in DX:AX (C passes it, so those two need not be kept).
;   asm_entry_  the C entries of an assembly bank (f_NAME_, which C calls
;               as void f_NAME(void)): the routine is in asm_fn. As C
;               expects of a function without arguments, every register
;               but AX is kept (Watcom keeps values in DX across calls).
; asm_fn is read before anything else runs, so nesting (an assembly routine
; calling C that calls assembly) is fine.

.8086
.model medium

.data
extrn _A:byte, _X:byte, _Y:byte, _fN:byte, _fZ:byte, _fC:byte
extrn _MAP_BANK:byte, _ROM_BANK_STORE:byte, _ROM_STORES:dword
extrn _trace_a:byte, _trace_x:byte, _trace_y:byte
public _asm_fn
_asm_fn dd 0

.code
extrn entry_trace_:far, rd_:far
extrn _rom_page:word
public asm_call_, asm_entry_, asm_trace_, rd_fast_

; rd_fast: the generated code's read at an address it could not place
; (what rd_ does), AX the address, the byte back in AL. ROM whose 512-byte
; page lies in one data run comes straight from the store (rom_page in
; cpu.c); the rest (the other ROM pages, the hardware registers) through
; rd_. To its callers it is a C function: BX, CX, SI, DI kept; AX, DX, ES
; and the flags not. (The C path, rd_ then rom_read, costs about 75 8086
; instructions a read, most of it Watcom's register saves; this about 25.)
rd_fast_ proc far
        cmp     ah, 80h
        jb      rf_c
        push    bx
        push    cx
        mov     bl, ah
        mov     cl, 5
        shr     bl, cl                  ; the 8 KB window, 4-7
        xor     bh, bh
        mov     ch, byte ptr _MAP_BANK[bx]      ; the bank in it (0-31)
        mov     bl, ch
        mov     cl, 4
        shl     bx, cl                  ; bank * 16 pages
        mov     dl, ah
        shr     dl, 1
        and     dl, 15
        add     bl, dl                  ; + the 512-byte page (no carry: bank * 16 ends in 0)
        shl     bx, 1
        mov     dx, seg _rom_page
        mov     es, dx
        mov     dx, es:_rom_page[bx]
        test    dx, dx
        jz      rf_split                ; (the page holds more than one run)
        mov     bl, ch
        xor     bh, bh
        mov     bl, byte ptr _ROM_BANK_STORE[bx]
        shl     bx, 1
        shl     bx, 1
        les     bx, dword ptr _ROM_STORES[bx]
        and     ax, 1FFFh
        add     ax, dx                  ; offset in the bank + 1 + (store offset - page offset)
        add     bx, ax
        mov     al, es:[bx-1]
        pop     cx
        pop     bx
        retf
rf_split:
        pop     cx
        pop     bx
rf_c:
        jmp     far ptr rd_
rd_fast_ endp

; asm_trace: a routine's entry (gen_c.py --asm-trace): trace_bank and
; trace_addr set, A X Y in AL BL CL. entry_trace (cpu.c) records it; every
; register and the flags are kept.
asm_trace_ proc far
        pushf
        push    ax
        push    es
        mov     _trace_a, al
        mov     _trace_x, bl
        mov     _trace_y, cl
        call    far ptr entry_trace_
        pop     es
        pop     ax
        popf
        retf
asm_trace_ endp

asm_call_ proc far
        mov     word ptr _asm_fn, ax
        mov     word ptr _asm_fn + 2, dx
        jmp     asm_entry_
asm_call_ endp

asm_entry_ proc far
        inc     bp                      ; a traceable frame (the overlay manager)
        push    bp
        mov     bp, sp
        push    bx
        push    cx
        push    dx
        push    si
        push    di
        push    es
        push    word ptr _asm_fn + 2    ; fn: [bp - 16] offset, [bp - 14] segment
        push    word ptr _asm_fn
        mov     al, _A
        mov     bl, _X
        mov     bh, 0
        mov     cl, _Y
        mov     ch, 0
        mov     ah, _fN                 ; AH: SF = N, ZF = Z, CF = C
        and     ah, 80h
        mov     dl, _fC
        and     dl, 1
        or      ah, dl
        cmp     byte ptr _fZ, 0
        jnz     ac_nz
        or      ah, 40h
ac_nz:
        call    dword ptr [bp - 16]
        mov     _A, al                  ; AH: N Z C at its return
        mov     _X, bl
        mov     _Y, cl
        mov     dl, ah
        and     dl, 80h
        mov     _fN, dl
        mov     dl, ah
        and     dl, 1
        mov     _fC, dl
        mov     dl, ah
        not     dl
        rol     dl, 1
        rol     dl, 1
        and     dl, 1
        mov     _fZ, dl
        add     sp, 4
        pop     es
        pop     di
        pop     si
        pop     dx
        pop     cx
        pop     bx
        mov     sp, bp
        pop     bp
        dec     bp
        retf
asm_entry_ endp

end
