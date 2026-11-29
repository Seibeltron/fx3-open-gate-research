#!/usr/bin/env python3
"""Generate FX3 7.02 C site/guard tables from Arcane Lantern's verified FX3 designs (a3049e6)
plus our hardware-verified avdec32_fx3_v1 in-camera 3:2 playback fix, verifying every stock
byte against unpacked Sony ILME-FX3 7.02 firmware images.
Also builds a non-destructive patched copy of libIMDB.so registering libopengate.so in
hardware-proven active cold+warm boot slot [51] (id=0x32f, libInfraGetVersion.so passthrough).
"""
import hashlib
import json
import os
import struct
from pathlib import Path

RESEARCH = Path(os.environ.get("FX3_RESEARCH_DIR", Path(__file__).resolve().parent.parent))
DESIGNS = Path(os.environ.get("FX3_KIT_DIR", Path(__file__).resolve().parent.parent.parent / "fx3-open-gate-test")) / "windows/tools/modding/designs"
DEV = Path(os.environ.get("FX3_UNPACKED_DIR", str(RESEARCH / "unpacked/firmware.tar_unpacked/0700_part_image/dev")))
OUT = RESEARCH / "emu/build"
OUT.mkdir(parents=True, exist_ok=True)

CP_BASE = 0x108000
STORED_REC_ADDR = 0x01FDE5C4  # mode 12 (0x8c0) stored record in FX3 7.02 RAM

# Domain constants matching libopengate.c
DOM_CP = 0
DOM_CP_STORED = 1
DOM_AVCAM = 2
DOM_LIBMPR = 3
DOM_AVCAM_CODE = 4

# Feature group flags matching libopengate.c
GRP_REC = 1
GRP_PB  = 2


def sha256(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def diff_runs(base_addr: int, old_b: bytes, new_b: bytes, skip_offsets=()):
    """Split two equal-length blobs into contiguous differing byte runs."""
    assert len(old_b) == len(new_b)
    skip = set(skip_offsets)
    runs = []
    i = 0
    n = len(old_b)
    while i < n:
        if i in skip or old_b[i] == new_b[i]:
            i += 1
            continue
        start = i
        while i < n and i not in skip and old_b[i] != new_b[i]:
            i += 1
        # Keep each run <= 64 bytes so DMA line writes stay compact
        pos = start
        while pos < i:
            end = min(pos + 64, i)
            runs.append((base_addr + pos, old_b[pos:end], new_b[pos:end]))
            pos = end
    return runs


def main():
    cp_img = (DEV / "nflasha8_unpacked/cpapp-b.bin").read_bytes()
    av_img = (DEV / "nflasha3_unpacked/av-cam.bin").read_bytes()
    lm_img = (DEV / "nflasha15_unpacked/lib/libmpr.so").read_bytes()
    imdb_img = (DEV / "nflasha15_unpacked/lib/libIMDB.so").read_bytes()

    sites = []   # (domain, grp, addr, old_bytes, new_bytes, step_name)
    guards = []  # (domain, grp, addr, expected_bytes, step_name)

    def check_file(dom, addr, expected, label):
        if dom == DOM_CP:
            off = addr - CP_BASE
            if 0 <= off and off + len(expected) <= len(cp_img):
                got = cp_img[off:off + len(expected)]
                assert got == expected, f"CP mismatch at {hex(addr)} ({label}): got {got.hex()}, want {expected.hex()}"
                return "file"
            return "ram-only"
        elif dom in (DOM_AVCAM, DOM_AVCAM_CODE):
            got = av_img[addr:addr + len(expected)]
            assert got == expected, f"av-cam mismatch at {hex(addr)} ({label})"
            return "file"
        elif dom == DOM_LIBMPR:
            got = lm_img[addr:addr + len(expected)]
            assert got == expected, f"libmpr mismatch at {hex(addr)} ({label})"
            return "file"
        return "ram-only"

    # 1. ogsq_fx3_v1 (L5: sensor cells + two 3000-byte records + stored record)
    sq = json.loads((DESIGNS / "ogsq_fx3_v1.json").read_text())
    for p in sq["patches"]:
        addr = int(p["addr"], 16)
        old_b = bytes.fromhex(p["old"])
        new_b = bytes.fromhex(p["new"])
        check_file(DOM_CP, addr, old_b, f"ogsq:{p['kind']}")
        if len(old_b) > 64:
            for ra, ro, rn in diff_runs(addr, old_b, new_b):
                sites.append((DOM_CP, GRP_REC, ra, ro, rn, "L5"))
        else:
            sites.append((DOM_CP, GRP_REC, addr, old_b, new_b, "L5"))
    sr = sq["stored_record"]
    sr_old = bytes.fromhex(sr["stock"])
    sr_new = bytes.fromhex(sr["design"])
    sr_skip = sr.get("run_time_offsets_left_alone", [])
    for ra, ro, rn in diff_runs(STORED_REC_ADDR, sr_old, sr_new, sr_skip):
        sites.append((DOM_CP_STORED, GRP_REC, ra, ro, rn, "L5"))

    # 2. outsz2560_fx3_v1 (L16: RAM-initialized movie size table word + 2 guards)
    outsz = json.loads((DESIGNS / "outsz2560_fx3_v1.json").read_text())
    for g in outsz["guards"]:
        guards.append((DOM_CP, GRP_REC, int(g["ram_address"], 16), bytes.fromhex(g["bytes"]), "L16"))
    for s in outsz["sites"]:
        sites.append((DOM_CP, GRP_REC, int(s["ram_address"], 16), bytes.fromhex(s["old"]), bytes.fromhex(s["new"]), "L16"))

    # 3. ogfile2560_hs_s_fx3_v2 (L19v2: 101 av-cam + 6 libmpr incl. MP4 headers)
    hs = json.loads((DESIGNS / "ogfile2560_hs_s_fx3_v2.json").read_text())
    for p in hs["patches"]:
        dom = DOM_AVCAM if p["binary"] == "av-cam.bin" else DOM_LIBMPR
        addr = int(p["file_off"], 16)
        old_b = bytes.fromhex(p["old"])
        new_b = bytes.fromhex(p["new"])
        check_file(dom, addr, old_b, f"L19v2:{p['kind']}")
        sites.append((dom, GRP_REC, addr, old_b, new_b, "L19v2"))

    # 4. lcd32dsq_fx3_v1 (S16: 30 rear-screen/De-Squeeze words + 32 guards)
    lcd = json.loads((DESIGNS / "lcd32dsq_fx3_v1.json").read_text())
    for g in lcd["guards"]:
        addr = int(g["ram_address"], 16)
        gb = bytes.fromhex(g["bytes"])
        check_file(DOM_CP, addr, gb, "S16-guard")
        guards.append((DOM_CP, GRP_REC, addr, gb, "S16"))
    for s in lcd["sites"]:
        addr = int(s["ram_address"], 16)
        old_b = bytes.fromhex(s["old"])
        new_b = bytes.fromhex(s["new"])
        check_file(DOM_CP, addr, old_b, "S16-site")
        sites.append((DOM_CP, GRP_REC, addr, old_b, new_b, "S16"))

    # 5. ogfilesi2560_fx3_v1 (I19: 16 av-cam + 1 libmpr for XAVC S-I 4K All-Intra)
    si = json.loads((DESIGNS / "ogfilesi2560_fx3_v1.json").read_text())
    for p in si["patches"]:
        dom = DOM_AVCAM if p["binary"] == "av-cam.bin" else DOM_LIBMPR
        addr = int(p["file_off"], 16)
        old_b = bytes.fromhex(p["old"])
        new_b = bytes.fromhex(p["new"])
        check_file(dom, addr, old_b, f"I19:{p['kind']}")
        sites.append((dom, GRP_REC, addr, old_b, new_b, "I19"))

    # 6. avdec32_fx3_v1 (hardware-verified on ILME-FX3 7.02: 11 av-cam.bin code words + 1 data word)
    # Ordered so code words come BEFORE data word 0xbf8e70 (forward ON writes code first, reverse OFF writes data first!)
    avdec32_code = [
        (0x1C6628, 0x11595149, 0x115E0149),  # vdt_flow_pcie_read_image 4K->8K cutoff -> 0x488
        (0x218AB4, 0x52808FA2, 0x52808F82),  # P29 alloc1 0x47d -> 0x47c
        (0x218AC0, 0x52808FB4, 0x52808F94),  # P29 alloc1 log copy
        (0x218B30, 0x52808FE2, 0x52808FC2),  # P29 alloc2 0x47f -> 0x47e
        (0x218B3C, 0x52808FF5, 0x52808FD5),  # P29 alloc2 log copy
        (0x21A2C8, 0x321F0BE8, 0x528001A8),  # 10-bit OutputFormat 14 -> 13 (5/4 EBC)
        (0x2381A0, 0x115952E9, 0x115E02E9),  # imola_dec_state extent_info cutoff -> 0x369
        (0x238264, 0x115952E9, 0x115E02E9),  # imola_dec_state extent_info log cutoff -> 0x369
        (0x2385EC, 0x1159514A, 0x115E014A),  # imola_dec_state helper cutoff -> 0x369
        (0x23BAD0, 0x11595309, 0x115E0309),  # imola_dec_state yc_unit_type cutoff -> 0x369
        (0x23D878, 0xAA1703E0, 0x14000017),  # 10-bit PLAY_PROPERTY_NOTIFY ycCompress = 5
    ]
    for off, stock_w, new_w in avdec32_code:
        old_b = struct.pack("<I", stock_w)
        new_b = struct.pack("<I", new_w)
        check_file(DOM_AVCAM_CODE, off, old_b, "avdec32-code")
        sites.append((DOM_AVCAM_CODE, GRP_PB, off, old_b, new_b, "AVDEC32"))
    # Data guards + data site 0xbf8e70 (4096x2160 -> 7690x4320)
    for goff, glen in [(0xBF8E74, 12), (0xBF8E80, 16), (0xBF8E90, 16), (0xBF8EA0, 12)]:
        gb = av_img[goff:goff + glen]
        guards.append((DOM_AVCAM, GRP_PB, goff, gb, "AVDEC32-guard"))
    d_old = struct.pack("<I", 0x08701000)
    d_new = struct.pack("<I", 0x10E01E0A)
    check_file(DOM_AVCAM, 0xBF8E70, d_old, "avdec32-data")
    sites.append((DOM_AVCAM, GRP_PB, 0xBF8E70, d_old, d_new, "AVDEC32"))

    # Sanity: ensure no duplicate/overlapping (domain, addr) sites
    seen = set()
    for dom, grp, addr, old_b, new_b, step in sites:
        norm_dom = DOM_AVCAM if dom == DOM_AVCAM_CODE else dom
        for off in range(len(old_b)):
            key = (norm_dom, addr + off)
            assert key not in seen, f"Overlapping site at dom={dom} addr={hex(addr+off)} ({step})"
            seen.add(key)

    # Pack byte pool and emit fx3_sites.h
    pool = bytearray()
    guard_rows = []
    for dom, grp, addr, exp_b, step in guards:
        off = len(pool)
        pool.extend(exp_b)
        guard_rows.append((dom, grp, addr, len(exp_b), off, step))

    site_rows = []
    for dom, grp, addr, old_b, new_b, step in sites:
        old_off = len(pool)
        pool.extend(old_b)
        new_off = len(pool)
        pool.extend(new_b)
        site_rows.append((dom, grp, addr, len(old_b), old_off, new_off, step))

    lines = [
        "/* Auto-generated by emu/gen_sites.py from ArcaneLantern/fx3-open-gate-test @ a3049e6",
        " * + hardware-verified avdec32_fx3_v1 in-camera 3:2 playback fix.",
        " * Every file-backed site and guard verified byte-for-byte against unpacked FX3 7.02 firmware.",
        " */",
        "#ifndef FX3_SITES_H",
        "#define FX3_SITES_H",
        "#include <stdint.h>",
        "",
        "enum { DOM_CP = 0, DOM_CP_STORED = 1, DOM_AVCAM = 2, DOM_LIBMPR = 3, DOM_AVCAM_CODE = 4 };",
        "enum { GRP_REC = 1, GRP_PB = 2 };",
        f"#define FX3_STORED_REC_ADDR 0x{STORED_REC_ADDR:08x}u",
        f"#define FX3_GUARD_COUNT {len(guard_rows)}u",
        f"#define FX3_SITE_COUNT  {len(site_rows)}u",
        "",
        "struct fx3_guard { uint8_t dom; uint8_t grp; uint8_t len; uint8_t _pad; uint16_t off; uint16_t _pad2; uint32_t addr; };",
        "struct fx3_site  { uint8_t dom; uint8_t grp; uint8_t len; uint8_t _pad; uint16_t old_off; uint16_t new_off; uint32_t addr; };",
        "",
        f"static const uint8_t FX3_POOL[{len(pool)}] = {{",
    ]
    for i in range(0, len(pool), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in pool[i:i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")
    lines.append(f"static const struct fx3_guard FX3_GUARDS[{len(guard_rows)}] = {{")
    for dom, grp, addr, ln, off, step in guard_rows:
        lines.append(f"    {{ {dom}, {grp}, {ln}, 0, {off}, 0, 0x{addr:08x}u }}, /* {step} */")
    lines.append("};")
    lines.append("")
    lines.append(f"static const struct fx3_site FX3_SITES[{len(site_rows)}] = {{")
    for dom, grp, addr, ln, oo, no, step in site_rows:
        lines.append(f"    {{ {dom}, {grp}, {ln}, 0, {oo}, {no}, 0x{addr:08x}u }}, /* {step} */")
    lines.append("};")
    lines.append("#endif")
    (OUT / "fx3_sites.h").write_text("\n".join(lines) + "\n")

    # Emit JSON summary for emulator verification
    summary = {
        "guard_count": len(guard_rows),
        "site_count": len(site_rows),
        "pool_bytes": len(pool),
        "stored_rec_addr": hex(STORED_REC_ADDR),
        "stored_rec_stock_hex": sr_old.hex(),
        "outsz_guards": [(hex(int(g["ram_address"], 16)), g["bytes"]) for g in outsz["guards"]],
        "outsz_sites": [(hex(int(s["ram_address"], 16)), s["old"], s["new"]) for s in outsz["sites"]],
        "sites": [
            {"dom": dom, "grp": grp, "addr": addr, "old": old_b.hex(), "new": new_b.hex(), "step": step}
            for dom, grp, addr, old_b, new_b, step in sites
        ],
        "guards": [
            {"dom": dom, "grp": grp, "addr": addr, "bytes": exp_b.hex(), "step": step}
            for dom, grp, addr, exp_b, step in guards
        ],
    }
    (OUT / "fx3_sites_manifest.json").write_text(json.dumps(summary, indent=2))

    # Build non-destructive patched libIMDB.so hooking hardware-proven live cold+warm boot slot [51]
    # (id=0x32f, libInfraGetVersion.so — confirmed live in /proc/snsc_boot_time at 400.811 ms).
    # Keeps GetVersion_{init,exit,sus,res} symbol names intact so libopengate.so forwards 100% to stock.
    patched = bytearray(imdb_img)
    replacements = [
        (b"libInfraGetVersion.so\x00", b"libopengate.so\x00"),
    ]
    for old_s, new_s in replacements:
        assert len(new_s) <= len(old_s)
        pos = patched.find(old_s)
        assert pos >= 0, f"String {old_s!r} not found in libIMDB.so"
        assert patched.find(old_s, pos + 1) < 0, f"String {old_s!r} not unique in libIMDB.so"
        padded = new_s + b"\x00" * (len(old_s) - len(new_s))
        patched[pos:pos + len(old_s)] = padded
    assert len(patched) == len(imdb_img)
    (OUT / "libIMDB_patched.so").write_bytes(bytes(patched))

    by_step = {}
    for _, _, _, old_b, _, step in sites:
        by_step[step] = by_step.get(step, 0) + len(old_b)
    print(f"Verified all file-backed sites/guards against unpacked FX3 7.02 binaries.")
    print(f"Generated {OUT / 'fx3_sites.h'}: {len(guard_rows)} guards, {len(site_rows)} sites ({len(pool):,} B pool)")
    print(f"Changed bytes by step: {by_step}")
    print(f"Generated {OUT / 'libIMDB_patched.so'} slot [51] id=0x32f ({len(patched):,} B, sha256={sha256(bytes(patched))[:16]}...)")


if __name__ == "__main__":
    main()
