# scaletest: Wolf3D's ScalePost, the column drawer that froze under jit=4:
# a height from a table, masked, halved, clamped against a maximum, the
# index of a far pointer read through SS:BP and called. DS and SS differ
# (as after Wolf3D's LDS of the texture), and the 32-bit registers' high
# halves hold garbage, as native code may leave them. EAX at the end: a
# hash of every index and every call's result: the JIT against the
# interpreter.
	.code16
	.text
start:
	mov	$0x3000, %ax            # DS: the heights, the maximum
	mov	%ax, %ds
	mov	$0x3800, %ax            # SS: the far pointers (and the stack)
	mov	%ax, %ss
	mov	$0xfffe, %sp
	# 64 far pointers at SS:0100, 4 bytes each: entry i is 2000:stub+4*i
	xor	%bx, %bx
	mov	$stubs, %ax
1:	mov	%ax, %ss:0x100(%bx)
	movw	$0x2000, %ss:0x102(%bx)
	add	$4, %ax
	add	$4, %bx
	cmp	$256, %bx
	jb	1b
	# heights: 256 words at DS:0400, a spread of values (some odd, some over the maximum)
	xor	%bx, %bx
	mov	$0x1357, %ax
2:	mov	%ax, 0x400(%bx)
	imul	$0x6b, %ax, %ax
	add	$0x3b, %ax
	and	$0x3ff, %ax
	add	$2, %bx
	cmp	$512, %bx
	jb	2b
	movw	$200, 0x10              # the maximum, shifted left 2 (a multiple of 4)
	movw	$0x0040, 0x20           # the far pointer LDS takes: 3000:0040
	movw	$0x3000, 0x22
	# the high halves: garbage
	mov	$0x5a5a1234, %ebp
	mov	$0xa5a50000, %ebx
	mov	$0x3c3c0000, %esi
	mov	$0x00010000, %edx
	mov	$300, %cx
3:	push	%cx
	xor	%cl, %cl
4:	mov	%cl, %bl                # BX = the column: BL from CL, BH as it was
	and	$0x7f, %bx
	shl	$1, %bx
	mov	0x400(%bx), %bp
	.byte	0x81, 0xe5, 0xf8, 0xff  # and $0xfff8, %bp (Wolf3D's own encoding, imm16)
	shr	$1, %bp
	cmp	0x10, %bp
	jle	5f
	mov	0x10, %bp
5:	add	$0x100, %bp
	add	%bp, %dx
	lds	0x20, %si               # (DS: a far pointer at DS:0020, 3000:...)
	lcall	*0(%bp)
	push	%ss
	pop	%ax
	mov	$0x3000, %ax
	mov	%ax, %ds
	rol	$3, %edx
	inc	%cl
	jnz	4b
	pop	%cx
	loop	3b
	mov	%edx, %eax
	hlt

# 64 stubs of 4 bytes: add the entry's number to DX, back
	.align	4
stubs:
	.irp	n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63
	add	$\n, %dl
	lret
	.endr
