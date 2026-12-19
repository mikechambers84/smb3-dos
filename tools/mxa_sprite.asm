; mx_sprite_run: bx = struct spr_run (mx.c), whose fields it changes.
; The reference is sprite_run in mx.c. Each row: its opaque pixels (from
; the sprite cache's masks) allowed by the clip; the claim bitmap tested
; and set 16 bits at a time; those behind the background dropped; then the
; pixels that show, as plane bits (bit ph + k for pixel k, by the bit
; reversal table and a shift), select the planes of each of the row's
; three bytes in turn, and the cached byte is latch-copied there (write
; mode 1, set by the caller; the sequencer index must be 2). Returns ax
; nonzero if a row was drawn (SR_DRAWN too). The run is read through ss
; (= ds) by bp, the cached rows through es.
SR_SRC     equ 0
SR_SSTEP   equ 2
SR_OM      equ 4
SR_OSTEP   equ 6
SR_N       equ 8
SR_CLIP    equ 10
SR_CLAIM   equ 12
SR_SH      equ 14
SR_TWO     equ 16
SR_BEHIND  equ 18
SR_VRAM    equ 20
SR_PH      equ 22
SR_REV     equ 24
SR_DRAWN   equ 26

mx_sprite_run proc far
        push    bp
        mov     bp, bx                  ; the run (ss = ds)
        mov     ax, 0A000h
        mov     es, ax
        mov     si, [bp + SR_SRC]
        mov     di, [bp + SR_VRAM]
sr_row:
        mov     bx, [bp + SR_OM]
        mov     al, [bx]                ; the row's opaque pixels
        and     al, [bp + SR_CLIP]      ; o: opaque and allowed
        jz      sr_next
        mov     ah, al
        xor     al, al
        mov     cl, [bp + SR_SH]
        shr     ax, cl                  ; w: o in the claim bytes' bits
        mov     bx, [bp + SR_CLAIM]
        mov     dh, [bx]
        xor     dl, dl
        cmp     byte ptr [bp + SR_TWO], 0
        je      sr_one
        mov     dl, [bx + 1]
        or      [bx + 1], al
sr_one:
        or      [bx], ah                ; all of o claimed
        not     dx
        and     ax, dx                  ; not claimed before
        shl     ax, cl
        mov     al, ah                  ; vis
        mov     bx, [bp + SR_BEHIND]
        or      bx, bx
        jz      sr_front
        mov     ah, [bx]                ; the opaque background pixels
        not     ah
        and     al, ah
sr_front:
        or      al, al
        jz      sr_next
        mov     bx, [bp + SR_REV]
        xlat                            ; bit k: pixel k shows
        xor     ah, ah
        mov     cl, [bp + SR_PH]
        shl     ax, cl                  ; bit ph + k
        mov     bx, ax
        mov     dx, 3C5h
        and     al, 15
        jz      sr_b1
        out     dx, al                  ; the first byte's planes
        mov     al, es:[si]
        mov     es:[di], al             ; latch copy
sr_b1:
        mov     al, bl
        mov     cl, 4
        shr     al, cl
        jz      sr_b2
        out     dx, al
        mov     al, es:[si + 1]
        mov     es:[di + 1], al
sr_b2:
        mov     al, bh
        and     al, 15
        jz      sr_shown
        out     dx, al
        mov     al, es:[si + 2]
        mov     es:[di + 2], al
sr_shown:
        mov     byte ptr [bp + SR_DRAWN], 1
sr_next:
        mov     ax, [bp + SR_OSTEP]
        add     [bp + SR_OM], ax
        add     si, [bp + SR_SSTEP]
        add     word ptr [bp + SR_CLAIM], 32
        add     di, PITCH
        cmp     word ptr [bp + SR_BEHIND], 0
        je      sr_nb
        inc     word ptr [bp + SR_BEHIND]
sr_nb:
        dec     word ptr [bp + SR_N]
        jnz     sr_row
        mov     al, 15
        mov     dx, 3C5h
        out     dx, al                  ; all planes again
        mov     ax, [bp + SR_DRAWN]
        pop     bp
        ret
mx_sprite_run endp

; mx_cells: draw cells of a run of consecutive nametable cells in one row
; from the tile cache. bx = struct cell_run (mx.c; cells in mx.c is the
; reference). A cell is drawn if tchg[its tile number] or its redo byte is
; nonzero: its cache key (bank << 8 | tile << 2 | palette) is looked up and
; the cached tile latch-copied at once. tchg NULL: no tile number changed,
; so only the redo bytes say; the cells not marked are passed over by repe
; scasb (about 4 cycles a cell on a 286, against about 46 one at a time). The caller has set write mode 1
; and all planes (latch_on in mx.c). At a tile not in the cache it stops,
; with the run's fields at that cell and its key in CR_KEY, and returns
; ax = 1 (mx.c decodes it and carries on); at the end of the run, ax = 0.
; CR_DRAWN counts the cells drawn.
CR_NT    equ 0
CR_RD    equ 2
CR_TCHG  equ 4
CR_N     equ 6
CR_AROW  equ 8
CR_SHROW equ 10
CR_CX    equ 12
CR_BANKT equ 14
CR_DST   equ 16
CR_KEYS  equ 18
CR_KEY   equ 20
CR_DRAWN equ 22

mx_cells proc far
        push    bp
        push    ds
        mov     bp, bx                  ; the run (ss = ds)
        mov     ax, 0A000h
        mov     es, ax
        mov     si, [bp + CR_NT]
        mov     di, [bp + CR_RD]
        mov     cx, [bp + CR_N]
        mov     bx, [bp + CR_TCHG]
        or      bx, bx
        jz      cl_fast                 ; (no tile number changed)
; (The fields CR_CX and CR_DST stay as they came in while the cells are
; gone over: a cell's place in the run is CR_N - cx, worked out when one is
; drawn, so passing over a cell writes no memory: 7 instructions, about 32
; cycles on a 286, against 9 and 46 keeping the fields up to date. A
; background CHR bank animation has every visible cell looked at.)
cl_next:
        lodsb                           ; the tile number
        mov     dl, al
        xlat                            ; tchg[tile]
        inc     di
        or      al, [di - 1]            ; or its redo byte
        jnz     cl_draw
        loop    cl_next
cl_end:
        xor     ax, ax
        jmp     cl_out
cl_after:                               ; (a cell drawn)
        or      bx, bx                  ; (bx: tchg, NULL in the fast way)
        jz      cl_fnext
        loop    cl_next
        jmp     cl_end
cl_fnext:
        dec     cx
cl_fast:
        jcxz    cl_end
        cmp     byte ptr [di], 0
        je      cl_fscan
        inc     di                      ; the next cell is marked (the usual case: marks come
        lodsb                           ; in blocks), no scan
        mov     dl, al
        jmp     cl_draw
cl_fscan:
        mov     ax, ds
        mov     es, ax                  ; (the redo bytes are near data)
        mov     dx, di
        xor     al, al
        repe    scasb                   ; to just past the next marked cell's redo byte
        je      cl_end                  ; (none: the run's end)
        mov     ax, di
        sub     ax, dx
        dec     ax                      ; the cells passed over
        add     si, ax                  ; their tile numbers
        inc     cx                      ; (the marked cell counted again, as in cl_next)
        mov     ax, 0A000h
        mov     es, ax
        lodsb                           ; its tile number
        mov     dl, al
cl_draw:
        push    bx
        push    cx
        mov     ax, [bp + CR_N]
        sub     ax, cx
        mov     [bp + CR_KEY], ax       ; (this cell's place in the run; CR_KEY is free till a miss)
        mov     al, dl
        mov     cl, 6
        shr     al, cl
        xor     ah, ah
        mov     bx, [bp + CR_BANKT]
        add     bx, ax
        mov     dh, [bx]                ; key high byte: the tile's CHR bank
        and     dl, 63
        shl     dl, 1
        shl     dl, 1                   ; tile in the bank << 2
        mov     ax, [bp + CR_KEY]
        add     ax, [bp + CR_CX]        ; its nametable column
        mov     bx, ax
        shr     bx, 1
        shr     bx, 1
        add     bx, [bp + CR_AROW]
        mov     ch, [bx]                ; the attribute byte
        and     al, 2
        or      al, [bp + CR_SHROW]
        mov     cl, al
        shr     ch, cl
        and     ch, 3
        or      dl, ch                  ; dx = the key
        mov     ax, dx
        mov     cl, 7
        shr     ax, cl
        xor     ax, dx
        and     ax, 127                 ; the set
        mov     cl, 3
        shl     ax, cl                  ; its first key's offset (4 words a set)
        mov     bx, [bp + CR_KEYS]
        add     bx, ax
        cmp     [bx], dx
        je      cl_hit
        add     bx, 2
        cmp     [bx], dx
        je      cl_hit
        add     bx, 2
        cmp     [bx], dx
        je      cl_hit
        add     bx, 2
        cmp     [bx], dx
        je      cl_hit
        pop     cx                      ; not cached: stop at this cell, the fields at it
        pop     bx
        mov     ax, [bp + CR_KEY]
        add     [bp + CR_CX], ax
        shl     ax, 1
        add     [bp + CR_DST], ax
        mov     [bp + CR_KEY], dx
        dec     si
        dec     di
        mov     [bp + CR_NT], si
        mov     [bp + CR_RD], di
        mov     [bp + CR_N], cx
        mov     ax, 1
        jmp     cl_out
cl_hit:
        sub     bx, [bp + CR_KEYS]      ; the way * 2
        mov     cl, 3
        shl     bx, cl
        add     bx, MX_CACHE            ; the cached tile: MX_CACHE + way * 16
        push    si
        push    di
        mov     si, bx
        mov     di, [bp + CR_KEY]
        shl     di, 1
        add     di, [bp + CR_DST]       ; this cell's place: CR_DST + 2 a cell
        mov     ax, es
        mov     ds, ax                  ; (the run is read through ss meanwhile)
        movsb
        movsb
        add     di, PITCH - 2
        movsb
        movsb
        add     di, PITCH - 2
        movsb
        movsb
        add     di, PITCH - 2
        movsb
        movsb
        add     di, PITCH - 2
        movsb
        movsb
        add     di, PITCH - 2
        movsb
        movsb
        add     di, PITCH - 2
        movsb
        movsb
        add     di, PITCH - 2
        movsb
        movsb
        mov     ax, ss
        mov     ds, ax
        pop     di
        pop     si
        pop     cx
        pop     bx
        inc     word ptr [bp + CR_DRAWN]
        jmp     cl_after
cl_out:
        pop     ds
        pop     bp
        ret
mx_cells endp

; mx_sprites: bx = struct spr_fast (mx.c), ax = the first sprite (OAM
; index) to look at. Draws sprites from there in OAM order while each is
; the usual case: its lines all in one band with sprites on, above line 240
; and the split, not behind the background, and its rows in the sprite
; cache (its CHR bank from spr_bankt: each band's 8 slots, filled by
; sprites()). Each as sprites() in mx.c (the reference, which does the
; other cases) does it: the run (SF_RUN) set up
; and drawn by mx_sprite_run, its claim bytes noted for clearing
; (clr_claim, clr_n, clr_two; nclr counts on past 128), and if a row was
; drawn its rectangle (spr_rect, spr_idx, nspr). Sprites below line 239 are
; passed over. Returns ax = the first sprite left to the C code, or 64.
.data
extrn _hw_oam:byte, _spr_keep:byte, _line_band:byte, _spr_band:byte
extrn _spr_bankt:byte
extrn _sc_kv:byte, _sc_kb:word, _sc_om:byte, _claim:byte
extrn _nclr:word, _clr_claim:word, _clr_n:byte, _clr_two:byte
extrn _nspr:word, _spr_rect:word, _spr_idx:byte
.code
SF_SPLIT equ 0
SF_BASE  equ 2
SF_XOFS  equ 4
                        ; (6, 8: unused)
SF_I     equ 10
SF_TOP   equ 12
SF_H     equ 14
SF_BI    equ 16
SF_SPARE equ 18
SF_RUN   equ 20

mx_sprites proc far
        push    bp
        push    si
        push    di
        mov     bp, bx                  ; (ss = ds)
        mov     [bp + SF_I], ax
ms_next:
        mov     ax, [bp + SF_I]
        cmp     ax, 64
        jb      ms_one
        jmp     ms_out                  ; (all done: ax = 64)
ms_one:
        mov     si, ax
        shl     si, 1
        shl     si, 1
        add     si, offset DGROUP:_hw_oam   ; the sprite's 4 bytes: Y, tile, attributes, X
        mov     dl, [si]
        xor     dh, dh
        inc     dx                      ; its first line
        cmp     dx, 240
        jb      ms_vis
        inc     word ptr [bp + SF_I]    ; (below the picture: passed over)
        jmp     ms_next
ms_vis:
        mov     bx, ax
        cmp     byte ptr _spr_keep[bx], 0
        je      ms_nokeep
        jmp     ms_c                    ; (left on the page: the C notes it)
ms_nokeep:
        mov     [bp + SF_TOP], dx
        mov     bx, dx
        mov     bl, byte ptr _line_band[bx]
        xor     bh, bh
        mov     [bp + SF_BI], bx        ; its band
        mov     cl, 3
        shl     bx, cl
        mov     di, offset DGROUP:_spr_band
        add     di, bx                  ; the band's: h, on, clipl, -, tab8, end
        cmp     byte ptr [di + 1], 0
        jne     ms_on
        jmp     ms_c                    ; (sprites off in the band)
ms_on:
        mov     al, [di]
        xor     ah, ah
        mov     [bp + SF_H], ax
        add     dx, ax                  ; the line after it
        cmp     dx, [di + 6]
        ja      ms_cj                   ; (into the next band)
        cmp     dx, 240
        ja      ms_cj
        cmp     dx, [bp + SF_SPLIT]
        ja      ms_cj                   ; (into the status area)
        test    byte ptr [si + 2], 20h
        jnz     ms_cj                   ; (behind the background)
        ; the clip (bit 7: the leftmost pixel): past the right edge, the left 8 pixels
        mov     al, 0FFh
        mov     cl, [si + 3]
        cmp     cl, 248
        jbe     ms_c1
        sub     cl, 248
        shl     al, cl
ms_c1:
        mov     cl, [si + 3]
        cmp     cl, 8
        jae     ms_c2
        cmp     byte ptr [di + 2], 0
        je      ms_c2
        mov     ah, 0FFh
        neg     cl
        add     cl, 8
        shr     ah, cl
        and     al, ah
ms_c2:
        xor     ah, ah
        mov     [bp + SF_RUN + SR_CLIP], ax
        ; the pattern address: 8x16, the table from the tile's bit 0; 8x8, the band's
        mov     al, [si + 1]
        xor     ah, ah
        cmp     byte ptr [bp + SF_H], 16
        jne     ms_a8
        mov     bl, al
        and     al, 0FEh
        mov     cl, 4
        shl     ax, cl
        test    bl, 1
        jz      ms_ak
        or      ah, 10h
        jmp     ms_ak
ms_cj:
        jmp     ms_c
ms_a8:
        mov     cl, 4
        shl     ax, cl
        add     ax, [di + 4]
ms_ak:
        ; its 1 KB slot k = a >> 10, and the band's CHR bank there
        mov     bl, ah
        shr     bl, 1
        shr     bl, 1
        mov     dl, byte ptr [bp + SF_BI]
        mov     cl, 3
        shl     dl, cl
        add     bl, dl
        xor     bh, bh
        mov     dl, byte ptr _spr_bankt[bx]
        xor     dh, dh
        ; the cache key: kb = bank << 6 | tile in the bank (dx), kv (al)
        mov     cl, 6
        shl     dx, cl
        and     ax, 3F0h
        mov     cl, 4
        shr     ax, cl
        or      dx, ax
        mov     al, [si + 2]
        mov     ah, al
        and     al, 3
        shl     al, 1
        shl     al, 1
        shl     al, 1                   ; palette << 3
        or      al, 40h
        test    ah, 40h
        jz      ms_k1
        or      al, 4                   ; flipped horizontally
ms_k1:
        cmp     byte ptr [bp + SF_H], 16
        jne     ms_k2
        or      al, 20h
ms_k2:
        mov     bl, [si + 3]
        add     bl, byte ptr [bp + SF_XOFS]
        and     bl, 3
        or      al, bl                  ; the plane phase
        ; its set and four ways
        mov     bx, dx
        mov     cl, 4
        shr     bx, cl
        xor     bx, dx
        xor     bl, al
        and     bx, 15
        shl     bx, 1
        shl     bx, 1
        mov     cx, 4
ms_way:
        cmp     byte ptr _sc_kv[bx], al
        jne     ms_wnext
        mov     di, bx
        shl     di, 1
        cmp     word ptr _sc_kb[di], dx
        je      ms_hit
ms_wnext:
        inc     bx
        loop    ms_way
        jmp     ms_c                    ; (not cached: the C decodes it)
ms_hit:
        ; the run: the cached rows (slot bx), flipped vertically or not
        mov     ax, bx
        mov     cl, 4
        shl     ax, cl                  ; w * 16
        mov     di, ax
        add     di, offset DGROUP:_sc_om
        mov     dx, ax
        shl     ax, 1
        add     ax, dx                  ; w * 48
        add     ax, 11648               ; MX_SPRITES + w * 48
        test    byte ptr [si + 2], 80h
        jz      ms_nofl
        mov     dx, [bp + SF_H]
        dec     dx                      ; the last row first
        add     di, dx
        mov     cx, dx
        shl     dx, 1
        add     dx, cx
        add     ax, dx
        mov     word ptr [bp + SF_RUN + SR_SSTEP], -3
        mov     word ptr [bp + SF_RUN + SR_OSTEP], -1
        jmp     ms_fl
ms_nofl:
        mov     word ptr [bp + SF_RUN + SR_SSTEP], 3
        mov     word ptr [bp + SF_RUN + SR_OSTEP], 1
ms_fl:
        mov     [bp + SF_RUN + SR_SRC], ax
        mov     [bp + SF_RUN + SR_OM], di
        mov     ax, [bp + SF_H]
        mov     [bp + SF_RUN + SR_N], ax
        ; the claim bitmap's byte: claim[top][x >> 3]; x & 7; a second byte if x < 248
        mov     ax, [bp + SF_TOP]
        mov     cl, 5
        shl     ax, cl
        mov     dl, [si + 3]
        xor     dh, dh
        mov     cl, 3
        shr     dx, cl
        add     ax, dx
        add     ax, offset DGROUP:_claim
        mov     [bp + SF_RUN + SR_CLAIM], ax
        mov     dl, [si + 3]
        mov     al, dl
        and     dl, 7
        mov     [bp + SF_RUN + SR_SH], dx
        xor     dx, dx
        cmp     al, 248
        jae     ms_one2
        inc     dx
ms_one2:
        mov     [bp + SF_RUN + SR_TWO], dx
        mov     word ptr [bp + SF_RUN + SR_BEHIND], 0
        mov     word ptr [bp + SF_RUN + SR_DRAWN], 0
        ; VRAM: base + top * 72 + (rx >> 2), plane rx & 3 (rx = xofs + x)
        mov     ax, [bp + SF_TOP]
        mov     cl, 3
        shl     ax, cl                  ; top * 8
        mov     dx, ax
        shl     dx, 1
        shl     dx, 1
        shl     dx, 1                   ; top * 64
        add     ax, dx
        add     ax, [bp + SF_BASE]
        mov     dl, [si + 3]
        xor     dh, dh
        add     dx, [bp + SF_XOFS]
        mov     cx, dx
        and     cx, 3
        mov     [bp + SF_RUN + SR_PH], cx
        shr     dx, 1
        shr     dx, 1
        add     ax, dx
        mov     [bp + SF_RUN + SR_VRAM], ax
        ; its claim bytes, for clearing (counted on past 128: all cleared then)
        mov     bx, word ptr _nclr
        cmp     bx, 128
        jae     ms_noclr
        mov     ax, [bp + SF_RUN + SR_CLAIM]
        mov     di, bx
        shl     di, 1
        mov     word ptr _clr_claim[di], ax
        mov     al, byte ptr [bp + SF_H]
        mov     byte ptr _clr_n[bx], al
        mov     al, byte ptr [bp + SF_RUN + SR_TWO]
        mov     byte ptr _clr_two[bx], al
ms_noclr:
        inc     word ptr _nclr
        push    si
        lea     bx, [bp + SF_RUN]
        call    far ptr mx_sprite_run
        pop     si
        or      ax, ax
        jz      ms_skip
        ; drawn: its rectangle x, top, x + 8, top + h, and its OAM index
        mov     bx, word ptr _nspr
        mov     di, bx
        mov     cl, 3
        shl     di, cl
        mov     al, [si + 3]
        xor     ah, ah
        mov     word ptr _spr_rect[di], ax
        add     ax, 8
        mov     word ptr _spr_rect[di + 4], ax
        mov     ax, [bp + SF_TOP]
        mov     word ptr _spr_rect[di + 2], ax
        add     ax, [bp + SF_H]
        mov     word ptr _spr_rect[di + 6], ax
        mov     al, byte ptr [bp + SF_I]
        mov     byte ptr _spr_idx[bx], al
        inc     word ptr _nspr
ms_skip:
        inc     word ptr [bp + SF_I]
        jmp     ms_next
ms_c:
        mov     ax, [bp + SF_I]
ms_out:
        pop     di
        pop     si
        pop     bp
        ret
mx_sprites endp

; mx_clear_claims: the claim bitmap's bytes the frame's runs used cleared
; for next time (clr_claim, clr_n rows 32 bytes apart, clr_two: two bytes
; a row), or all of it if there were more than 128 runs (sprites() in mx.c
; is the reference). 16 rows of two bytes, an 8x16 sprite's: unrolled.
mx_clear_claims proc far
        push    si
        push    di
        xor     ax, ax
        mov     cx, word ptr _nclr
        cmp     cx, 128
        jbe     mc_list
        push    ds
        pop     es
        mov     di, offset DGROUP:_claim
        mov     cx, 240 * 32 / 2
        rep     stosw
        jmp     mc_out
mc_list:
        xor     si, si
        jcxz    mc_out
mc_run:
        mov     bx, si
        shl     bx, 1
        mov     di, word ptr _clr_claim[bx]
        mov     dl, byte ptr _clr_n[si]
        or      dl, dl
        jz      mc_nx
        cmp     byte ptr _clr_two[si], 0
        je      mc_one
        cmp     dl, 16
        jne     mc_two
        mov     [di + 0], ax
        mov     [di + 32], ax
        mov     [di + 64], ax
        mov     [di + 96], ax
        mov     [di + 128], ax
        mov     [di + 160], ax
        mov     [di + 192], ax
        mov     [di + 224], ax
        mov     [di + 256], ax
        mov     [di + 288], ax
        mov     [di + 320], ax
        mov     [di + 352], ax
        mov     [di + 384], ax
        mov     [di + 416], ax
        mov     [di + 448], ax
        mov     [di + 480], ax
        jmp     mc_nx
mc_two:
        mov     [di], ax
        add     di, 32
        dec     dl
        jnz     mc_two
        jmp     mc_nx
mc_one:
        mov     [di], al
        add     di, 32
        dec     dl
        jnz     mc_one
mc_nx:
        inc     si
        loop    mc_run
mc_out:
        pop     di
        pop     si
        ret
mx_clear_claims endp
