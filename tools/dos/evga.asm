; EVGA mode: the 256 KB filled, the start address moved all round by 64 words a retrace, the CPU busy in extended
; and VGA memory meanwhile; a key ends it. The mode: the first digit pair of the command line (0D, 10, 12)
org 100h
        mov al,[82h]
        sub al,'0'
        mov ah,[83h]
        cmp ah,'a'
        jb .u
        sub ah,32
.u:
        sub ah,'0'
        cmp ah,9
        jbe .d
        sub ah,7
.d:     shl al,4
        or al,ah
        xor ah,ah
        int 10h
        mov dx,3c4h
        mov cx,4
        mov ax,0102h
.pl:    push cx
        push ax
        out dx,ax
        mov cx,0a000h
        mov es,cx
        xor di,di
        mov bl,al
        mov bl,ah
        mov cx,8000h
.f:     mov ax,di
        shr ax,6
        and al,bl
        jz .z
        mov al,0ffh
.z:     mov ah,al
        stosw
        loop .f
        pop ax
        pop cx
        shl ah,1
        loop .pl
        xor si,si
.m:     add si,280
        mov dx,3d4h
        mov al,0ch
        mov bx,si
        mov ah,bh
        out dx,ax
        inc al
        mov ah,bl
        out dx,ax
        mov dx,3dah
.a:     in al,dx
        test al,8
        jnz .a
.b:     push ds
        mov ax,3000h
        mov ds,ax
        mov es,ax
        push si
        xor si,si
        mov di,8000h
        mov cx,1000
        rep movsw
        pop si
        pop ds
        in al,dx
        test al,8
        jz .b
        mov ah,1
        int 16h
        jz .m
        xor ax,ax
        int 16h
        mov ax,3
        int 10h
        ret
