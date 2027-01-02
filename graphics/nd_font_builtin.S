/**
 * Novus OS - embedded default outline face (Noto Sans SC subset).
 *
 * Linked into NOVUS.EFI so the desktop has a real outline sans face on a
 * stock install without spending the 8 MiB system partition's free space
 * (font.bin already fills most of it). tools/mkfsnovus still seeds the
 * bitmap atlas; the outline bytes live here.
 */
    .section .rdata,"dr"
    .globl g_nd_builtin_sans
    .balign 16
g_nd_builtin_sans:
    .incbin "third_party/fonts/NotoSansSC-subset.ttf"
    .globl g_nd_builtin_sans_end
g_nd_builtin_sans_end:
