; The CGA renderer's writing to the card (cga.c), 8086 instructions only
; (Open Watcom WASM, medium model). The C version in cga.c (put_jobs) is
; the reference and is used on the PC.

.8086
.model medium

.code
public cga_put_jobs

SW      equ     66                      ; a strip line's bytes
CP      equ     168 * SW                ; one shifted copy of the strip

; (variables in the code segment: the data segment is not ours to choose)
card_seg        dw      0B800h          ; the card's memory
writes          dw      0               ; writes made, this call
jobs_left       dw      0

; struct put_job (14 bytes): +0 the source's segment, +2 its offset,
; +4 the bytes there (n1), +6 the offset of the rest (the same segment),
; +8 the bytes in all, +10 the offset of the first in the shown lines'
; segment, +12 its offset in the card's memory.
;
; cga_put_jobs: bx = the jobs (near), cx = how many, dx = the shown
; lines' segment. Each job's bytes are compared with what the card shows
; (the shown copy), a word at a time (repe cmpsw); those that differ are
; written to the shown copy and to the card. Returns ax = the writes
; made (words, and bytes at an odd end).
cga_put_jobs proc far
        push    bp
        push    ds
        cld
        mov     bp, bx
        mov     cs:jobs_left, cx
        mov     cs:writes, 0
        mov     es, dx
        jcxz    finish
job:
        mov     ds, ss:[bp]
        mov     si, ss:[bp + 2]
        mov     di, ss:[bp + 10]
        mov     bx, ss:[bp + 12]
        sub     bx, di                  ; the card's offset = di + bx
        mov     cx, ss:[bp + 4]
        call    run
        mov     cx, ss:[bp + 8]
        sub     cx, ss:[bp + 4]
        jz      next
        mov     si, ss:[bp + 6]
        call    run
next:
        add     bp, 14
        dec     cs:jobs_left
        jnz     job
finish:
        mov     ax, cs:writes
        pop     ds
        pop     bp
        ret
cga_put_jobs endp

; cga_put_strip: the picture lines that show the strip, compared from the
; strip and written where they differ (as cga_put_jobs), but those a
; flag marks (not changed, or with sprites: composed elsewhere); a line
; whose copy shown is stale (cga.c: stale[]) derived first. bx = the pass
; (near): +0 the lines, +2 the first line's offset in the shown lines'
; segment, +4 its offset in the card's memory, +6 1 if the first line is
; odd (the card's odd lines are 2000h on), +8 the offset of its strip
; line (the copy shown), +10 the lines before the strip's lines wrap
; round, +12 the offset in a strip line of the line's byte 'start', +14
; the bytes from there, +16 the rest's (from the strip line's start), +18
; start (0, or 2: the left 8 pixels clipped, the backdrop), +20 the
; backdrop's word, +22 the lines' flags (near, 1 byte a line: not 0, left
; alone), +24 stale[] (near), +26 the first line's strip line, +28 the
; copy's bit in stale[] (0 for copy 0), +30 8 - 2 * the copy, +32 the
; copy's offset from copy 0. dx = the strip's segment, cx = the shown
; lines'. Returns ax = the writes made.
r_n             dw      0
r_shown         dw      0
r_card          dw      0
r_odd           dw      0
r_row           dw      0
r_wrap          dw      0
r_off1          dw      0
r_len1          dw      0
r_len2          dw      0
r_start         dw      0
r_back          dw      0
r_flags         dw      0
r_stale         dw      0
r_r             dw      0
r_kbit          dw      0
r_shift         dw      0
r_copy          dw      0
r_sseg          dw      0

public cga_put_strip
cga_put_strip proc far
        push    bp
        push    ds
        cld
        mov     cs:r_sseg, cx           ; (the shown lines' segment)
        mov     si, bx
        push    cs
        pop     es
        mov     di, offset r_n
        mov     cx, 17
        rep     movsw                   ; (the pass into the variables above)
        mov     cs:writes, 0
        mov     cx, cs:r_sseg
        mov     ds, dx                  ; the strip
        mov     es, cx                  ; the shown lines
        mov     dx, cx
        cmp     cs:r_n, 0
        je      ps_done
ps_line:
        mov     si, cs:r_flags
        cmp     byte ptr ss:[si], 0
        jne     ps_next
        mov     si, cs:r_stale
        add     si, cs:r_r
        mov     al, byte ptr cs:r_kbit
        test    byte ptr ss:[si], al
        jz      ps_fresh
        not     al
        and     byte ptr ss:[si], al
        call    derive_row
ps_fresh:
        mov     di, cs:r_shown
        mov     bx, cs:r_card
        sub     bx, di                  ; the card's offset = di + bx
        cmp     cs:r_start, 0
        je      ps_body
        mov     ax, cs:r_back           ; the left 8 pixels: the backdrop
        cmp     es:[di], ax
        je      ps_same
        mov     es:[di], ax
        mov     es, cs:card_seg
        mov     es:[bx + di], ax
        mov     es, dx
        inc     cs:writes
ps_same:
        add     di, 2
ps_body:
        mov     si, cs:r_row
        add     si, cs:r_off1
        mov     cx, cs:r_len1
        call    run
        mov     cx, cs:r_len2
        jcxz    ps_next
        mov     si, cs:r_row
        call    run
ps_next:
        inc     cs:r_flags
        inc     cs:r_r
        cmp     cs:r_r, 168
        jne     ps_r
        mov     cs:r_r, 0
ps_r:
        add     cs:r_shown, 64
        mov     ax, 2000h               ; even line to odd: 2000h on
        cmp     cs:r_odd, 0
        je      ps_even
        mov     ax, 80 - 2000h          ; odd to even: the next pair of lines
ps_even:
        add     cs:r_card, ax
        xor     cs:r_odd, 1
        add     cs:r_row, SW
        dec     cs:r_wrap
        jnz     ps_nowrap
        sub     cs:r_row, CP            ; (round to the strip's first line)
ps_nowrap:
        dec     cs:r_n
        jnz     ps_line
ps_done:
        mov     ax, cs:writes
        pop     ds
        pop     bp
        ret
cga_put_strip endp

; derive_row: the copy shown of the current strip line from copy 0 (as
; cga_derive; ds = the strip); dx back to the shown lines' segment
derive_row proc near
        mov     si, cs:r_row
        mov     di, si
        sub     si, cs:r_copy
        mov     cl, byte ptr cs:r_shift
        lodsb
        mov     ah, al
        mov     bx, SW - 1
dr_loop:
        lodsb
        mov     dx, ax
        shr     dx, cl
        mov     [di], dl
        inc     di
        mov     ah, al
        dec     bx
        jnz     dr_loop
        mov     al, [si - SW]
        mov     dx, ax
        shr     dx, cl
        mov     [di], dl
        mov     dx, cs:r_sseg
        ret
derive_row endp

; run: cx bytes at ds:si against es:di (the shown copy, segment dx);
; the card at B800:di+bx
run     proc near
        shr     cx, 1
        pushf                           ; (CF: an odd byte at the end)
        jcxz    words_done
words:
        repe    cmpsw
        je      words_done              ; (all the same to the end)
        mov     ax, [si - 2]
        mov     es:[di - 2], ax
        mov     es, cs:card_seg
        mov     es:[bx + di - 2], ax
        mov     es, dx
        inc     cs:writes
        jcxz    words_done
        jmp     words
words_done:
        popf
        jnc     run_done
        cmpsb
        je      run_done
        mov     al, [si - 1]
        mov     es:[di - 1], al
        mov     es, cs:card_seg
        mov     es:[bx + di - 1], al
        mov     es, dx
        inc     cs:writes
run_done:
        ret
run     endp

; ---- the playfield strip (cga.c: put_rows, derive_copy) -----------------------


public cga_rows, cga_derive

; cga_rows: bx = the job (near): +0 the offset of the first row's pixels
; (a word, the leftmost pixel in the top bits; rows 2 bytes apart), +2 of
; copy 0's byte 2s on the first line (both in segment dx), +4 how many
; rows, +6 how many before the strip's lines wrap round (back to its line
; 0), +8 the first line's row_changed byte, +10 its stale byte (near;
; cga.c). Each line: row_changed set; ax = 1: the 3 bytes around byte 2s
; in copies 1-3 derived too (copy k byte j = bytes j, j+1 of copy 0 as a
; word, shifted right by 8 - 2k: so s must be 1-31, the bytes not
; wrapping round the line); ax = 0: the line's stale byte set (the copies
; derived when shown).
rows_wrap       dw      0

cga_rows proc far
        push    bp
        mov     es, dx
        mov     si, [bx]
        mov     di, [bx + 2]
        mov     dx, [bx + 4]
        mov     cx, [bx + 6]
        mov     cs:rows_wrap, cx
        mov     bp, [bx + 10]           ; (ss:[bp]: the stale bytes)
        mov     bx, [bx + 8]
        call    rows_body
        pop     bp
        ret
cga_rows endp

; cga_rows_multi: the rows of several cells on the same lines, as
; cga_rows. bx = the job (near): +0 how many rows, +2 how many before the
; strip's lines wrap round, +4 the first line's row_changed byte, +6 its
; stale byte, +8 how many cells, +10 the cells (near, 4 bytes each: the
; offset of the cell's first row's pixels, of copy 0's byte 2s on the
; first line); dx = the segment; ax = 1: derive the copies too.
m_n             dw      0
m_wrap          dw      0
m_changed       dw      0
m_stale         dw      0
m_count         dw      0
m_eager         dw      0

public cga_rows_multi
cga_rows_multi proc far
        push    bp
        mov     es, dx
        mov     cs:m_eager, ax
        mov     ax, [bx]
        mov     cs:m_n, ax
        mov     ax, [bx + 2]
        mov     cs:m_wrap, ax
        mov     ax, [bx + 4]
        mov     cs:m_changed, ax
        mov     ax, [bx + 6]
        mov     cs:m_stale, ax
        mov     cx, [bx + 8]
        mov     cs:m_count, cx
        mov     bx, [bx + 10]
        jcxz    m_done
m_cell:
        push    bx
        mov     si, [bx]
        mov     di, [bx + 2]
        mov     dx, cs:m_n
        mov     ax, cs:m_wrap
        mov     cs:rows_wrap, ax
        mov     bp, cs:m_stale
        mov     bx, cs:m_changed
        mov     ax, cs:m_eager
        call    rows_body
        pop     bx
        add     bx, 4
        dec     cs:m_count
        jnz     m_cell
m_done:
        pop     bp
        ret
cga_rows_multi endp

; rows_body: es:si the first row's pixels, es:di copy 0's byte 2s, dx
; rows, cs:rows_wrap, bx row_changed, ss:bp stale; ax = 1: eager
rows_body proc near
        mov     cl, 2
        or      ax, ax
        jz      lazy
eager:
        mov     ax, es:[si]
        xchg    al, ah                  ; (the left pixels first in memory)
        mov     es:[di], ax
        mov     ax, es:[di - 1]         ; bytes 2s-1, 2s
        xchg    al, ah
        shr     ax, cl
        mov     es:[di - 1 + 3 * CP], al
        shr     ax, cl
        mov     es:[di - 1 + 2 * CP], al
        shr     ax, cl
        mov     es:[di - 1 + CP], al
        mov     ax, es:[di]             ; bytes 2s, 2s+1
        xchg    al, ah
        shr     ax, cl
        mov     es:[di + 3 * CP], al
        shr     ax, cl
        mov     es:[di + 2 * CP], al
        shr     ax, cl
        mov     es:[di + CP], al
        mov     ax, es:[di + 1]         ; bytes 2s+1, 2s+2
        xchg    al, ah
        shr     ax, cl
        mov     es:[di + 1 + 3 * CP], al
        shr     ax, cl
        mov     es:[di + 1 + 2 * CP], al
        shr     ax, cl
        mov     es:[di + 1 + CP], al
        mov     byte ptr ss:[bx], 1     ; (row_changed)
        add     si, 2
        add     di, SW
        inc     bx
        dec     cs:rows_wrap
        jnz     e_next
        sub     di, CP                  ; (round to the strip's line 0)
        sub     bx, 168
e_next:
        dec     dx
        jnz     eager
        ret
lazy:
        mov     ax, es:[si]
        xchg    al, ah
        mov     es:[di], ax
        mov     byte ptr ss:[bx], 1     ; (row_changed)
        mov     byte ptr [bp], 0Eh      ; (stale: copies 1-3)
        add     si, 2
        add     di, SW
        inc     bx
        inc     bp
        dec     cs:rows_wrap
        jnz     l_next
        sub     di, CP
        sub     bx, 168
        sub     bp, 168
l_next:
        dec     dx
        jnz     lazy
        ret
rows_body endp

; cga_derive: si = copy 0's line, di = copy k's line, both in segment dx,
; cl = 8 - 2k. Copy k byte j = (byte j << 8 | byte j+1) >> cl, round the
; line's end.
cga_derive proc far
        push    ds
        mov     ds, dx
        cld
        lodsb
        mov     ah, al                  ; ah = byte j
        mov     bx, SW - 1
der:
        lodsb                           ; al = byte j+1
        mov     dx, ax
        shr     dx, cl
        mov     [di], dl
        inc     di
        mov     ah, al
        dec     bx
        jnz     der
        mov     al, [si - SW]           ; (the last: with byte 0)
        mov     dx, ax
        shr     dx, cl
        mov     [di], dl
        pop     ds
        ret
cga_derive endp

; ---- finding the cells a CHR bank switch changed (cga.c: scan_cells) -----------

public cga_find

; cga_find: si = bytes (near), cx = how many, bx = a table of 256 (near).
; Returns ax = the index of the first byte the table marks (not 0), or cx
; if none does.
cga_find proc far
        mov     dx, cx
        jcxz    f_none
f_loop:
        lodsb
        xlat
        or      al, al
        jnz     f_hit
        loop    f_loop
f_none:
        mov     ax, dx
        ret
f_hit:
        mov     ax, dx
        sub     ax, cx                  ; (cx: the bytes left, this one too)
        ret
cga_find endp

; ---- sprites (cga.c: sprite_node) ---------------------------------------------

public cga_sprites

node_base       dw      0
v_x             dw      0
v_w             dw      0
v_pv            dw      0
v_pm            dw      0

; cga_sprites: a line's sprite rows over the line, in list order (the
; first to claim a pixel shows). ax = the first node (an index; 0FFFFh:
; none), cx = the nodes' offset, dx = their segment; di = the line (64
; bytes, near, 2 to spare), si = the background's opaque pixels (32
; bytes, near, 2 to spare; read for sprites behind it), bx = the pixels
; claimed (34 bytes, near, zero at the start).
; A node (8 bytes): +0 the next (an index; 0FFFFh: the end), +2 the row's
; pixels (2 bits each, the leftmost in bits 15-14), +4 x, +5 its opaque
; pixels (bit 7 the leftmost; clipped), +6 bit 7: behind the background.
cga_sprites proc far
        push    bp
        mov     bp, bx                  ; the claims
        mov     es, dx
        mov     cs:node_base, cx
        mov     bx, ax
sp_next:
        cmp     bx, 0FFFFh
        jne     sp_node
        pop     bp
        ret
sp_node:
        shl     bx, 1
        shl     bx, 1
        shl     bx, 1
        add     bx, cs:node_base        ; es:bx = the node
        mov     al, es:[bx + 5]         ; m
        or      al, al
        jz      sp_skip
        push    bx
        mov     dl, es:[bx + 4]
        xor     dh, dh
        mov     cs:v_x, dx
        mov     dx, es:[bx + 2]
        mov     cs:v_w, dx
        mov     ah, es:[bx + 6]
        push    ax                      ; ah: behind, al: m
        ; the claims at x / 8 and the next byte: m there is m << 8 - x % 8
        mov     bx, cs:v_x
        mov     cl, bl
        and     cl, 7
        neg     cl
        add     cl, 8
        shr     bx, 1
        shr     bx, 1
        shr     bx, 1
        xor     ah, ah
        shl     ax, cl                  ; ax = m, as the claims' 16 bits
        add     bx, bp                  ; (bx + bp: not an 8086 address)
        mov     dx, [bx]
        xchg    dl, dh                  ; dx = the claims
        push    dx
        or      dx, ax
        xchg    dl, dh
        mov     [bx], dx
        sub     bx, bp
        pop     dx
        not     dx
        and     ax, dx                  ; the pixels not claimed before
        pop     dx                      ; dh: behind
        test    dh, 80h
        jz      sp_front
        mov     dx, [si + bx]           ; the background's opaque pixels
        xchg    dl, dh
        not     dx
        and     ax, dx                  ; (over the backdrop only)
sp_front:
        shr     ax, cl                  ; the pixels shown, as the row's 8
        or      ax, ax
        jz      sp_done
        push    si
        mov     si, ax
        shl     si, 1
        mov     dx, cs:expand_tab[si]   ; their mask, 2 bits a pixel
        pop     si
        mov     ax, cs:v_w
        and     ax, dx
        mov     cs:v_pv, ax
        mov     cs:v_pm, dx
        ; into the line's bytes x / 4 .. x / 4 + 2, from bit (x % 4) * 2
        mov     bx, cs:v_x
        mov     cl, bl
        and     cl, 3
        shl     cl, 1
        shr     bx, 1
        shr     bx, 1
        add     bx, di
        shr     ax, cl
        shr     dx, cl
        not     dx
        push    ax
        mov     ax, [bx]
        xchg    al, ah
        and     ax, dx
        pop     dx
        or      ax, dx
        xchg    al, ah
        mov     [bx], ax
        or      cl, cl
        jz      sp_done
        neg     cl
        add     cl, 8
        mov     ax, cs:v_pv
        mov     dx, cs:v_pm
        shl     ax, cl
        shl     dx, cl
        not     dl
        and     [bx + 2], dl
        or      [bx + 2], al
sp_done:
        pop     bx
sp_skip:
        mov     bx, es:[bx]             ; the next
        jmp     sp_next
cga_sprites endp

; each bit of a byte doubled: a mask of 2-bit pixels
expand_tab:
        dw      00000h, 00003h, 0000Ch, 0000Fh, 00030h, 00033h, 0003Ch, 0003Fh
        dw      000C0h, 000C3h, 000CCh, 000CFh, 000F0h, 000F3h, 000FCh, 000FFh
        dw      00300h, 00303h, 0030Ch, 0030Fh, 00330h, 00333h, 0033Ch, 0033Fh
        dw      003C0h, 003C3h, 003CCh, 003CFh, 003F0h, 003F3h, 003FCh, 003FFh
        dw      00C00h, 00C03h, 00C0Ch, 00C0Fh, 00C30h, 00C33h, 00C3Ch, 00C3Fh
        dw      00CC0h, 00CC3h, 00CCCh, 00CCFh, 00CF0h, 00CF3h, 00CFCh, 00CFFh
        dw      00F00h, 00F03h, 00F0Ch, 00F0Fh, 00F30h, 00F33h, 00F3Ch, 00F3Fh
        dw      00FC0h, 00FC3h, 00FCCh, 00FCFh, 00FF0h, 00FF3h, 00FFCh, 00FFFh
        dw      03000h, 03003h, 0300Ch, 0300Fh, 03030h, 03033h, 0303Ch, 0303Fh
        dw      030C0h, 030C3h, 030CCh, 030CFh, 030F0h, 030F3h, 030FCh, 030FFh
        dw      03300h, 03303h, 0330Ch, 0330Fh, 03330h, 03333h, 0333Ch, 0333Fh
        dw      033C0h, 033C3h, 033CCh, 033CFh, 033F0h, 033F3h, 033FCh, 033FFh
        dw      03C00h, 03C03h, 03C0Ch, 03C0Fh, 03C30h, 03C33h, 03C3Ch, 03C3Fh
        dw      03CC0h, 03CC3h, 03CCCh, 03CCFh, 03CF0h, 03CF3h, 03CFCh, 03CFFh
        dw      03F00h, 03F03h, 03F0Ch, 03F0Fh, 03F30h, 03F33h, 03F3Ch, 03F3Fh
        dw      03FC0h, 03FC3h, 03FCCh, 03FCFh, 03FF0h, 03FF3h, 03FFCh, 03FFFh
        dw      0C000h, 0C003h, 0C00Ch, 0C00Fh, 0C030h, 0C033h, 0C03Ch, 0C03Fh
        dw      0C0C0h, 0C0C3h, 0C0CCh, 0C0CFh, 0C0F0h, 0C0F3h, 0C0FCh, 0C0FFh
        dw      0C300h, 0C303h, 0C30Ch, 0C30Fh, 0C330h, 0C333h, 0C33Ch, 0C33Fh
        dw      0C3C0h, 0C3C3h, 0C3CCh, 0C3CFh, 0C3F0h, 0C3F3h, 0C3FCh, 0C3FFh
        dw      0CC00h, 0CC03h, 0CC0Ch, 0CC0Fh, 0CC30h, 0CC33h, 0CC3Ch, 0CC3Fh
        dw      0CCC0h, 0CCC3h, 0CCCCh, 0CCCFh, 0CCF0h, 0CCF3h, 0CCFCh, 0CCFFh
        dw      0CF00h, 0CF03h, 0CF0Ch, 0CF0Fh, 0CF30h, 0CF33h, 0CF3Ch, 0CF3Fh
        dw      0CFC0h, 0CFC3h, 0CFCCh, 0CFCFh, 0CFF0h, 0CFF3h, 0CFFCh, 0CFFFh
        dw      0F000h, 0F003h, 0F00Ch, 0F00Fh, 0F030h, 0F033h, 0F03Ch, 0F03Fh
        dw      0F0C0h, 0F0C3h, 0F0CCh, 0F0CFh, 0F0F0h, 0F0F3h, 0F0FCh, 0F0FFh
        dw      0F300h, 0F303h, 0F30Ch, 0F30Fh, 0F330h, 0F333h, 0F33Ch, 0F33Fh
        dw      0F3C0h, 0F3C3h, 0F3CCh, 0F3CFh, 0F3F0h, 0F3F3h, 0F3FCh, 0F3FFh
        dw      0FC00h, 0FC03h, 0FC0Ch, 0FC0Fh, 0FC30h, 0FC33h, 0FC3Ch, 0FC3Fh
        dw      0FCC0h, 0FCC3h, 0FCCCh, 0FCCFh, 0FCF0h, 0FCF3h, 0FCFCh, 0FCFFh
        dw      0FF00h, 0FF03h, 0FF0Ch, 0FF0Fh, 0FF30h, 0FF33h, 0FF3Ch, 0FF3Fh
        dw      0FFC0h, 0FFC3h, 0FFCCh, 0FFCFh, 0FFF0h, 0FFF3h, 0FFFCh, 0FFFFh

        end
