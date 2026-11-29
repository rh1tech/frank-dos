# xlat: DnCraptor's x86 → Thumb-2 translator

These files are copied unchanged from murm386, branch `jit`,
`src/fdos/xlat/` at commit ddc5be81 (2026-11-29), MIT
(github.com/DnCraptor/murm386). To update, copy the directory again.
Don't edit them here.

The host side is ours: src/xlat_host.inc, which i386.c includes in place
of jit16.inc when it's built with CPU_XLAT. It runs as the jit=1 overlay
variant. The design notes are in docs/external/murm386-FDOS-JIT-architecture.md.
