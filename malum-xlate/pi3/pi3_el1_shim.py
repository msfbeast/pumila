#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Inject ProjectMalum's ARMv8.0-A (Cortex-A53 / Pi 3) EL1 shim and LSE trap handler into vma2_arm64_pi3.img."""
from __future__ import annotations

import argparse
import os
import struct
import sys
from pathlib import Path

PI3_DIR = Path(__file__).resolve().parent
XLATE_DIR = PI3_DIR.parent
sys.path[:0] = [str(PI3_DIR), str(XLATE_DIR)]

import a53_errata  # noqa: E402
import clang_tools  # noqa: E402
import inject_el1_shim as inj  # noqa: E402
import lse_inline  # noqa: E402

PI3_LSE_EL1_VA = 0xFFFFFE0008D88000
PI3_LSE_EL1_SLOT = 0x4000
PI3_SIMD_VA = PI3_LSE_EL1_VA + PI3_LSE_EL1_SLOT  # simd_ext.c, lse_fast.S
PI3_SIMD_SLOT = 0x4000
EL1_SP0_VECTOR_VA = 0xFFFFFE0009EC8000
EL1_SP1_VECTOR_VA = 0xFFFFFE0009EC8200
XNU_EL1_SP0_SYNC_VA = 0xFFFFFE0009ECD6F8
XNU_EL1_SP1_SYNC_VA = 0xFFFFFE0009ECD968

# fleh_dispatch64 saves ESR/FAR/ELR into the arm_saved_state64 (x0), then for exceptions from EL0 calls
# recount's user-to-kernel accounting, whose LDADDs trap on ARMv8.0 and overwrite ESR_EL1 with EC=0. The
# handlers it then branches to read the registers again, so an EL0 page fault reached sleh_synchronous as an
# undefined instruction and was never paged in. Read the saved copies instead; x0 is still the saved state.
# (fleh_dispatch64 skips the FAR/ELR saves for some callers, but every fleh_synchronous caller gets them.)
XNU_FLEH_SAVED_STATE_READS = (
    (0xFFFFFE0009ECE594, 0xD5385201, 0xF9409001),  # fleh_synchronous: mrs x1, ESR_EL1  -> ldr x1, [x0, #0x120]
    (0xFFFFFE0009ECE598, 0xD5386002, 0xF9408C02),  # fleh_synchronous: mrs x2, FAR_EL1  -> ldr x2, [x0, #0x118]
    (0xFFFFFE0009ECE59C, 0xD538403E, 0xF940841E),  # fleh_synchronous: mrs x30, ELR_EL1 -> ldr x30, [x0, #0x108]
    (0xFFFFFE0009ECE6E0, 0xD5385201, 0xF9409001),  # fleh_serror:      mrs x1, ESR_EL1  -> ldr x1, [x0, #0x120]
)

PI3_SHIM_CFLAGS = [
    "-ffreestanding",
    "-nostdlib",
    "-Os",
    "-Wall",
    "-Wextra",
    "-mcpu=cortex-a53+nocrypto",
    "-mgeneral-regs-only",
    "-ffixed-x18",
    "-fno-pic",
    "-fno-stack-protector",
    "-DMALUM_PI3",
]

# The physical copy routine: "mrs x8, tpidr_el1", which starts turning preemption off. See copypv_touch.S.
XNU_COPYPV_VA = 0xFFFFFE000A0A301C
XNU_COPYPV_ORIG = 0xD538D088

PI3_LSE_CFLAGS = [
    "-ffreestanding",
    "-nostdlib",
    "-O2",
    "-Wall",
    "-Wextra",
    "-mcpu=cortex-a53+nocrypto",
    "-mgeneral-regs-only",
    "-ffixed-x18",
    "-fno-pic",
    "-fno-stack-protector",
]


# What lse_fast.S reads to find the direct map address of a page.
LSE_FAST_SYMS = ("flagm_ptov_table", "flagm_real_phys_size", "flagm_gphys_base", "flagm_gvirt_base")


def scan_armv8_0_only(blob: bytes, base_va: int, name: str) -> None:
    """Reject accidental ARMv8.1+ (LSE, LRCPC, PAC, PAN/UAO/SB) and cryptography instructions in compiled Pi 3 helpers."""
    bad: list[tuple[int, int, str]] = []
    for i in range(0, len(blob) - (len(blob) % 4), 4):
        w = struct.unpack_from("<I", blob, i)[0]
        va = base_va + i
        if (w & 0x3FA07C00) == 0x08A07C00:
            bad.append((va, w, "LSE_CAS"))
        elif (w & 0xBFA07C00) == 0x08207C00:
            bad.append((va, w, "LSE_CASP"))
        elif (w & 0x3F20FC00) == 0x38208000:
            bad.append((va, w, "LSE_SWP"))
        elif (w & 0x3F208C00) == 0x38200000:
            bad.append((va, w, "LSE_LDOP"))
        elif (w & 0x3FFFFC00) == 0x38BFC000:
            bad.append((va, w, "LRCPC_LDAPR"))
        elif (w & 0xFFFFF0FF) in (0xD500409F, 0xD500407F, 0xD503403F):
            bad.append((va, w, "MSR_PAN_UAO_SSBS_imm"))
        elif (w & 0xFFFFFFE0) in (0xD5184260, 0xD5384260, 0xD5184280, 0xD5384280):
            bad.append((va, w, "MSR_MRS_PAN_UAO"))
        elif w == 0xD50330FF:
            bad.append((va, w, "SB"))
        elif ((w & 0xFFFFCC00) in (0x4E284800, 0x5E280800) or (w & 0xFFE08C00) == 0x5E000000
              or (w & 0xBFE0FC00) == 0x0EE0E000):
            bad.append((va, w, "CRYPTO"))
    if bad:
        preview = ", ".join(f"{va:#x}:{kind}({w:#010x})" for va, w, kind in bad[:8])
        raise RuntimeError(f"{name} contains non-ARMv8.0 instructions: {preview}")


def compile_pi3_shim(work: Path, defsyms: dict[str, int], *, smp: bool = False,
                     libraries: bool = False) -> tuple[bytes, dict[str, int]]:
    work.mkdir(parents=True, exist_ok=True)
    script = f"""
ENTRY(malum_arm64e_el1_shim)
SECTIONS {{
  . = {inj.SHIM_VA:#x};
  .text : {{ *(.text.entry) *(.text.gicv2) *(.text*) *(.rodata*) }}
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
"""
    sources = [XLATE_DIR / "malum_el1_shim.c", XLATE_DIR / "fcma_fp.S", XLATE_DIR / "lse2_ops.S"]
    if not clang_tools.enabled():
        raise RuntimeError("Pi 3 build currently expects clang_tools (MALUM_TOOLS=clang)")
    flags = PI3_SHIM_CFLAGS + (["-DMALUM_PI3_SMP"] if smp else []) + (["-DPI3_LIB_ATOMICS"] if libraries else [])
    linked = clang_tools.build(work / "shim_pi3", sources, flags, script, defsyms)
    shim = clang_tools.text_only(linked, "EL1 shim (Pi 3)")
    syms = linked.symbols
    tramp_end = ((inj.SHIM_VA + len(shim) + 63) & ~63) + inj.TRAMP_COUNT * inj.TRAMP_STRIDE
    if not shim or tramp_end > inj.IMAGE4_GATE_VA:
        raise RuntimeError(
            f"Pi 3 shim ({len(shim)} B) + trampolines ({inj.TRAMP_COUNT * inj.TRAMP_STRIDE} B) "
            f"exceeds limit below {inj.IMAGE4_GATE_VA:#x} (tramp_end={tramp_end:#x})"
        )
    scan_armv8_0_only(shim, inj.SHIM_VA, "malum_el1_shim (Pi 3)")
    return shim, syms


def link_pi3_slot(work: Path, name: str, va: int, slot: int, defsyms: dict[str, int]) -> tuple[bytes, dict[str, int]]:
    work.mkdir(parents=True, exist_ok=True)
    script = f"""
MEMORY {{ slot (rx) : ORIGIN = {va:#x}, LENGTH = {slot:#x} }}
SECTIONS {{
  .text : {{ *(.text*) }} > slot
  .extra : {{ *(.data*) *(.bss*) *(.rodata*) *(COMMON) }} > slot
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
ASSERT(SIZEOF(.extra) == 0, "{name}.S must be pure .text")
"""
    linked = clang_tools.build(work / f"slot_{name}_pi3", [XLATE_DIR / f"{name}.S"], ["-march=armv8-a", "-DMALUM_PI3"], script, defsyms)
    code = clang_tools.text_only(linked, f"{name}.S (Pi 3)")
    syms = {k: v for k, v in linked.globals.items() if k not in defsyms}
    if not code or len(code) > slot or len(code) % 4:
        raise RuntimeError(f"{name}.S is {len(code)} B; slot holds {slot:#x} B")
    scan_armv8_0_only(code, va, f"{name}.S (Pi 3)")
    return code, syms


def assemble_pi3_hw_crypt(work: Path) -> bytes:
    src = XLATE_DIR / "hw_crypt.S"
    linked = clang_tools.build(
        work / "hw_crypt_pi3",
        [src],
        ["-mcpu=cortex-a53+nocrypto"],
        "SECTIONS { . = 0; .text : { *(.text*) } }",
    )
    code = bytearray(clang_tools.text_only(linked, "hw_crypt.S (Pi 3)"))
    syms = linked.symbols
    if len(code) > inj.HW_CRYPT_SIZE:
        raise RuntimeError(f"hw_crypt.S is {len(code)} B, max {inj.HW_CRYPT_SIZE}")
    for sym, target in inj.HW_CRYPT_CALLS.items():
        struct.pack_into("<I", code, syms[sym], inj.enc_bl(inj.HW_CRYPT_VA + syms[sym], target))
    out = bytes(code) + b"\x1f\x20\x03\xd5" * ((inj.HW_CRYPT_SIZE - len(code)) // 4)
    scan_armv8_0_only(out, inj.HW_CRYPT_VA, "hw_crypt.S (Pi 3)")
    return out


def compile_pi3_lse_el1(work: Path) -> tuple[bytes, dict[str, int]]:
    sub = work / "lse_el1_pi3"
    sub.mkdir(parents=True, exist_ok=True)
    script = f"""
MEMORY {{ lse (rx) : ORIGIN = {PI3_LSE_EL1_VA:#x}, LENGTH = {PI3_LSE_EL1_SLOT:#x} }}
SECTIONS {{
  .text : {{ *(.text*) *(.rodata*) }} > lse
  .extra : {{ *(.data*) *(.bss*) *(COMMON) }} > lse
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
ASSERT(SIZEOF(.extra) == 0, "lse_el1 must be pure .text/.rodata")
"""
    defsyms = {
        "xnu_el1_sp0_sync": XNU_EL1_SP0_SYNC_VA,
        "xnu_el1_sp1_sync": XNU_EL1_SP1_SYNC_VA,
        "xnu_copypv_resume": XNU_COPYPV_VA + 4,
    }
    linked = clang_tools.build(
        sub,
        [PI3_DIR / "lse_el1.S", PI3_DIR / "lse_el1.c", PI3_DIR / "crypto_core.c", PI3_DIR / "crypto_vregs.S",
         PI3_DIR / "copypv_touch.S"],
        PI3_LSE_CFLAGS,
        script,
        defsyms=defsyms,
    )
    code = clang_tools.text_only(linked, "lse_el1")
    if not code or len(code) > PI3_LSE_EL1_SLOT:
        raise RuntimeError(f"lse_el1 ({len(code)} B) does not fit in {PI3_LSE_EL1_SLOT:#x} B")
    scan_armv8_0_only(code, PI3_LSE_EL1_VA, "lse_el1")
    return code, linked.symbols


def compile_pi3_simd(work: Path, *, libraries: bool = False) -> tuple[bytes, dict[str, int]]:
    """simd_ext.c, which the EL0 shim calls for DotProd, RDM and FP16 instructions, lse_fast.S, and lib_atomics.c."""
    script = f"""
MEMORY {{ simd (rx) : ORIGIN = {PI3_SIMD_VA:#x}, LENGTH = {PI3_SIMD_SLOT:#x} }}
SECTIONS {{
  .text : {{ *(.text*) *(.rodata*) }} > simd
  .extra : {{ *(.data*) *(.bss*) *(COMMON) }} > simd
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
ASSERT(SIZEOF(.extra) == 0, "simd_ext must be pure .text/.rodata")
"""
    sources = [PI3_DIR / "simd_ext.c", PI3_DIR / "lse_fast.S"] + ([PI3_DIR / "lib_atomics.c"] if libraries else [])
    flags = PI3_LSE_CFLAGS + (["-DPI3_LIB_ATOMICS"] if libraries else [])
    linked = clang_tools.build(work / "simd_ext_pi3", sources, flags, script,
                               defsyms={name: inj.FLAGM_DEFSYMS[name] for name in LSE_FAST_SYMS})
    code = clang_tools.text_only(linked, "simd_ext")
    if not code or len(code) > PI3_SIMD_SLOT:
        raise RuntimeError(f"simd_ext ({len(code)} B) does not fit in {PI3_SIMD_SLOT:#x} B")
    scan_armv8_0_only(code, PI3_SIMD_VA, "simd_ext")
    return code, linked.symbols


def ensure_pi3_lse_el1(kc: bytearray, code: bytes, syms: dict[str, int], *, allow_already_patched: bool = False) -> None:
    sp0_orig = inj.enc_b(EL1_SP0_VECTOR_VA, XNU_EL1_SP0_SYNC_VA)
    sp1_orig = inj.enc_b(EL1_SP1_VECTOR_VA, XNU_EL1_SP1_SYNC_VA)
    lo, hi = PI3_LSE_EL1_VA, PI3_LSE_EL1_VA + PI3_LSE_EL1_SLOT
    for vec_va, orig in ((EL1_SP0_VECTOR_VA, sp0_orig), (EL1_SP1_VECTOR_VA, sp1_orig)):
        got = inj.rd32(kc, vec_va)
        tgt = inj.branch_target(vec_va, got)
        if got != orig and not (allow_already_patched and tgt is not None and lo <= tgt < hi):
            raise RuntimeError(f"unexpected EL1 sync vector @ {vec_va:#x}: {got:#010x} != {orig:#010x}")
    got = inj.rd32(kc, XNU_COPYPV_VA)
    tgt = inj.branch_target(XNU_COPYPV_VA, got)
    if got != XNU_COPYPV_ORIG and not (allow_already_patched and tgt is not None and lo <= tgt < hi):
        raise RuntimeError(f"unexpected physical copy instruction @ {XNU_COPYPV_VA:#x}: {got:#010x}")
    kc[inj.off(lo):inj.off(hi)] = code + struct.pack("<I", inj.NOP_INSN) * ((PI3_LSE_EL1_SLOT - len(code)) // 4)
    inj.wr32(kc, EL1_SP0_VECTOR_VA, inj.enc_b(EL1_SP0_VECTOR_VA, syms["malum_lse_el1_sp0_entry"]))
    inj.wr32(kc, EL1_SP1_VECTOR_VA, inj.enc_b(EL1_SP1_VECTOR_VA, syms["malum_lse_el1_sp1_entry"]))
    inj.wr32(kc, XNU_COPYPV_VA, inj.enc_b(XNU_COPYPV_VA, syms["malum_copypv_touch"]))


def ensure_fleh_saved_state_reads(kc: bytearray, *, allow_already_patched: bool = False) -> None:
    for va, orig, new in XNU_FLEH_SAVED_STATE_READS:
        got = inj.rd32(kc, va)
        if got != orig and not (allow_already_patched and got == new):
            raise RuntimeError(f"unexpected exception register read @ {va:#x}: {got:#010x} != {orig:#010x}")
    for va, _, new in XNU_FLEH_SAVED_STATE_READS:
        inj.wr32(kc, va, new)


# tmpfs mounts are refused when their file limit could use too much of the RAM. mount_tmpfs asks for
# 1,000,000 files (288 MB), which fails on a 1 GB board and stops macOS Recovery from starting. The limit
# reserves nothing, so accept it: b.ls -> b.
TMPFS_NODE_LIMIT = (0xFFFFFE0009E8B984, 0x540001A9, 0x1400000D)


def ensure_tmpfs_node_limit(kc: bytearray, *, allow_already_patched: bool = False) -> None:
    va, orig, new = TMPFS_NODE_LIMIT
    got = inj.rd32(kc, va)
    if got != orig and not (allow_already_patched and got == new):
        raise RuntimeError(f"unexpected tmpfs file limit check @ {va:#x}: {got:#010x} != {orig:#010x}")
    inj.wr32(kc, va, new)


# The kernel divides the timer's ticks within a second by its ticks a microsecond, rounded down. The Pi's 19.2 MHz
# (62.5 MHz in QEMU) is no whole number, so the last ticks of a second gave more than 999,999 microseconds, and the
# time until the next second came out negative: APFS then took a folder listing for endless and cut it short.
# Rounded up, a second's microseconds end early (at 960,000) but never run over.
USEC_DIVISOR = (
    0xFFFFFE000A0B15F4,
    (0x2A0803E9, 0x529BD06B, 0x72A8636B, 0x9BAB7D29, 0xD372FD29),
    (0x51000509, 0x5288480B, 0x72A001EB, 0x1ACB0929, 0x11000529),
)


def ensure_usec_divisor(kc: bytearray, *, allow_already_patched: bool = False) -> None:
    va, orig, new = USEC_DIVISOR
    got = tuple(inj.rd32(kc, va + 4 * i) for i in range(len(orig)))
    if got != orig and not (allow_already_patched and got == new):
        raise RuntimeError(f"unexpected clock setup @ {va:#x}: {' '.join(f'{w:#010x}' for w in got)}")
    for i, word in enumerate(new):
        inj.wr32(kc, va + 4 * i, word)


def main() -> None:
    repo = Path(__file__).resolve().parents[2]
    work_default = repo / "build" / "work"
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--kc-in", type=Path, default=work_default / "vma2_arm64_pi3.img")
    ap.add_argument("--kc-out", type=Path, default=work_default / "vma2_arm64_pi3_e.img")
    ap.add_argument("--work-dir", type=Path, default=work_default)
    ap.add_argument("--reinject", action="store_true")
    ap.add_argument("--smp", action="store_true", help="require naturally aligned guest atomics")
    ap.add_argument("--library-atomics", action="store_true", help="use the table of lib_atomics.py, if it is loaded")
    args = ap.parse_args()

    lse_code, lse_syms = compile_pi3_lse_el1(args.work_dir)
    # The EL0 shim has no room for the cryptography core; it calls the one in the EL1 handler's slot.
    simd_code, simd_syms = compile_pi3_simd(args.work_dir, libraries=args.library_atomics)
    calls = {"pi3_crypto_exec": lse_syms["pi3_crypto_exec"], "pi3_simd_exec": simd_syms["pi3_simd_exec"]}
    if args.library_atomics:
        calls["pi3_lib_atomics"] = simd_syms["pi3_lib_atomics"]
    shim, syms = compile_pi3_shim(args.work_dir, calls, smp=args.smp, libraries=args.library_atomics)
    cache_code, cache_syms = link_pi3_slot(args.work_dir, "a76_cache", inj.CACHE_VA, inj.CACHE_SLOT, inj.CACHE_DEFSYMS)
    flagm_defs = {**inj.FLAGM_DEFSYMS, "flagm_fp_regs": syms["flagm_fp_regs"], "pi3_lse_fast": simd_syms["pi3_lse_fast"]}
    flagm_code, flagm_syms = link_pi3_slot(args.work_dir, "flagm_fast", inj.FLAGM_FAST_VA, inj.FLAGM_FAST_SLOT, flagm_defs)
    gate_defs = {name: va for name, (va, _) in inj.IMAGE4_GATE_CALLEES.items()}
    gate_code, gate_syms = link_pi3_slot(args.work_dir, "image4_gate", inj.IMAGE4_GATE_VA, inj.IMAGE4_GATE_SLOT, gate_defs)

    kc = bytearray(args.kc_in.read_bytes())
    if args.reinject:
        old_end = inj.check_injected(kc)
        kc[inj.off(inj.SHIM_VA):inj.off(old_end)] = b"\0" * (old_end - inj.SHIM_VA)
        inj.install(kc, shim, syms)
        inj.ensure_halt_psci(kc, allow_already_patched=True)
        inj.ensure_text_crypter_stub(kc, allow_already_patched=True)
        inj.ensure_translated_impdef_inline(kc, allow_already_patched=True)
        inj.ensure_rosetta_aot_supplement(kc, allow_already_patched=True)
    else:
        inj.check_fresh(kc)
        inj.install(kc, shim, syms)
        inj.one_time_patches(
            kc,
            inj.find_function_by_strings(bytes(kc), inj.HALT_STRINGS),
            assemble_pi3_hw_crypt(args.work_dir),
            csr_config=inj.CSR_BASELINE,
        )

    inj.ensure_cache_support(kc, cache_code, cache_syms, allow_already_patched=args.reinject)
    inj.ensure_flagm_fast(kc, flagm_code, flagm_syms, allow_already_patched=args.reinject)
    inj.ensure_pac_key_inline(kc, allow_already_patched=args.reinject)
    inj.ensure_pac_switch_inline(kc, allow_already_patched=args.reinject)
    inj.ensure_lse2(kc, syms, allow_already_patched=args.reinject)
    inj.ensure_image4_gate(kc, gate_code, gate_syms, allow_already_patched=args.reinject)
    slot = (inj.off(PI3_LSE_EL1_VA), inj.off(PI3_LSE_EL1_VA) + PI3_LSE_EL1_SLOT)
    if args.reinject:
        a53_errata.unfix_843419(kc, *slot)
    ensure_pi3_lse_el1(kc, lse_code, lse_syms, allow_already_patched=args.reinject)
    kc[inj.off(PI3_SIMD_VA):inj.off(PI3_SIMD_VA) + PI3_SIMD_SLOT] = (
        simd_code + struct.pack("<I", inj.NOP_INSN) * ((PI3_SIMD_SLOT - len(simd_code)) // 4))
    ensure_fleh_saved_state_reads(kc, allow_already_patched=args.reinject)
    ensure_tmpfs_node_limit(kc, allow_already_patched=args.reinject)
    ensure_usec_divisor(kc, allow_already_patched=args.reinject)

    inline_va = (PI3_LSE_EL1_VA + len(lse_code) + 15) & ~15
    inline = lse_inline.install(kc, inj, inline_va, PI3_LSE_EL1_VA + PI3_LSE_EL1_SLOT - 0x200,
                                allow_already_patched=args.reinject)

    text = a53_errata.macho_segment(kc, "__TEXT_EXEC")
    fixed = a53_errata.fix_843419(kc, *text, inj.off(inline_va + inline), slot[1])

    tmp = args.kc_out.with_name(args.kc_out.name + ".tmp")
    tmp.write_bytes(kc)
    os.replace(tmp, args.kc_out)
    print(f"[PI3-SHIM] shim={len(shim)}B lse_el1={len(lse_code)}B inline={inline}B simd={len(simd_code)}B cache={len(cache_code)}B "
          f"flagm={len(flagm_code)}B gate={len(gate_code)}B erratum_843419={fixed} -> {args.kc_out}")


if __name__ == "__main__":
    main()
