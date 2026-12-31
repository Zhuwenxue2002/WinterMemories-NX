#!/usr/bin/env python3
"""WinterMemories DKSH (NVIDIA Maxwell SM52/SM53 / Tegra X1) shader register & scratch-spill audit tool.

Fails when any shader has per_warp_scratch_sz (scr) != 0 or constant buffer 1 size (cb1) != 0,
or (with --nro) when a .dksh blob is not embedded byte-for-byte in the NRO RomFS.
"""
import os
import struct
import sys


def parse_dksh(path: str) -> dict:
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 0x30 or data[:4] != b"DKSH":
        raise ValueError(f"Not a valid DKSH file: {path}")

    magic, hdr_sz, ctrl_sz, code_sz, programs_off, num_progs = struct.unpack_from("<4sIIIII", data, 0)
    del magic, hdr_sz, num_progs
    ptype, ep, gprs, cb1_off, cb1_sz, scr = struct.unpack_from("<IIIIII", data, programs_off)
    del ptype, cb1_off

    # Maxwell SM52/SM53 code inside DKSH begins after the 0x50-byte Shader Program Header (SPH).
    pos = ctrl_sz + ep + 0x50
    end = ctrl_sz + code_sz

    insts = 0
    tex = 0
    tex_lz = 0
    tex_slots = {}
    mufu = 0
    ipa = 0
    ipa_addrs = set()
    f2i = 0
    bra = 0
    ssy = 0
    sync_cnt = 0
    ret = 0
    exit_cnt = 0
    dep_bar = 0

    while pos + 32 <= end:
        for k in range(3):
            ins = struct.unpack_from("<Q", data, pos + 8 * (k + 1))[0]
            if ins == 0:
                continue
            insts += 1
            op16 = (ins >> 48) & 0xFFFF
            top8 = (ins >> 56) & 0xFF
            is_tex = False
            is_lz = False
            slot = None
            if (top8 & 0xF8) == 0xD8:
                is_tex = True
                mode = (ins >> 53) & 0x7
                if top8 in (0xD8, 0xD9, 0xDA, 0xDB) and mode in (1, 3):
                    is_lz = True
                slot = (ins >> 36) & 0x1FFF
            elif (op16 & 0xFFFC) == 0xC038 or (op16 & 0xFFF8) == 0xC030:
                is_tex = True
                slot = (ins >> 36) & 0x1FFF
                if ((ins >> 55) & 0x3) == 1:
                    is_lz = True
            if is_tex:
                tex += 1
                if is_lz:
                    tex_lz += 1
                key = f"0x{slot:x}" if slot is not None else "?"
                tex_slots[key] = tex_slots.get(key, 0) + 1
            elif (op16 & 0xFFF0) == 0x5080:
                mufu += 1
            elif (op16 & 0xFF00) == 0xE000:
                ipa += 1
                attr = (ins >> 28) & 0x3FF
                ipa_addrs.add(f"0x{attr:03x}")
            elif (op16 & 0xFFF0) == 0x5CB0:
                f2i += 1
            elif (op16 & 0xFFF0) == 0xE240:
                bra += 1
            elif (op16 & 0xFFF0) == 0xE290:
                ssy += 1
            elif (op16 & 0xFFF0) == 0xF0F0:
                sync_cnt += 1
            elif (op16 & 0xFFF0) in (0xE270, 0xE320):
                ret += 1
            elif (op16 & 0xFFF0) == 0xE300:
                exit_cnt += 1
            elif (op16 & 0xFFF0) == 0xF0A0:
                dep_bar += 1
        pos += 32

    return {
        "file": os.path.basename(path),
        "size": len(data),
        "code": code_sz,
        "gprs": gprs,
        "cb1": cb1_sz,
        "scr": scr,
        "insts": insts,
        "tex": tex,
        "tex_lz": tex_lz,
        "tex_slots": tex_slots,
        "mufu": mufu,
        "ipa": ipa,
        "ipa_addrs": sorted(ipa_addrs),
        "f2i": f2i,
        "bra": bra,
        "ssy": ssy,
        "sync": sync_cnt,
        "ret": ret,
        "exit": exit_cnt,
        "depbar": dep_bar,
    }


def main() -> int:
    nro_path = None
    args = sys.argv[1:]
    if "--nro" in args:
        idx = args.index("--nro")
        if idx + 1 >= len(args):
            print("ERROR: --nro requires a path", file=sys.stderr)
            return 2
        nro_path = args[idx + 1]
        args = args[:idx] + args[idx + 2:]

    if not args:
        print("Usage: audit-dksh.py [--nro <path.nro>] <shader.dksh...>", file=sys.stderr)
        return 2

    nro_bytes = open(nro_path, "rb").read() if nro_path else None
    failed = False

    for item in args:
        if "=" in item:
            label, path = item.split("=", 1)
        else:
            label, path = os.path.basename(item), item
        r = parse_dksh(path)
        embed_str = ""
        if nro_bytes is not None:
            raw = open(path, "rb").read()
            cnt = nro_bytes.count(raw)
            embed_str = f" | nro_embed={'OK(' + str(cnt) + ')' if cnt >= 1 else 'MISS!'}"
            if cnt < 1:
                failed = True
        verdict = ""
        if r["scr"] != 0:
            failed = True
            verdict += " | FAIL(scr!=0)"
        if r["cb1"] != 0:
            failed = True
            verdict += " | FAIL(cb1!=0)"
        print(
            f"{label:28s} | gprs={r['gprs']:2d} insts={r['insts']:4d} code={r['code']:5d} "
            f"tex={r['tex']:2d}(lz={r['tex_lz']:2d}) mufu={r['mufu']:2d} ipa={r['ipa']:2d} "
            f"f2i={r['f2i']:2d} bra={r['bra']:2d} ssy={r['ssy']:2d} ret={r['ret']} "
            f"scr={r['scr']} cb1={r['cb1']:3d}{embed_str}{verdict}"
        )
        print(f"    tex_slots={r['tex_slots']}  ipa_addrs={r['ipa_addrs']}")

    if failed:
        print("[WinterMemories] DKSH audit FAILED (scr/cb1 must be 0 and every blob embedded)", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
