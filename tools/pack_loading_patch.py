"""Pack ru_loading_index.json + ru_loading_patch.bin into loading_patch.pak (MGVP v1)."""
import argparse
import hashlib
import json
import os
import struct
import sys


def main() -> int:
    ap = argparse.ArgumentParser(description="Build loading_patch.pak for virtual data.rpf patching")
    ap.add_argument("--index", default=r"dist\GTA6_RU_VoiceMod_v1\ru_loading_index.json")
    ap.add_argument("--bin", default=r"dist\GTA6_RU_VoiceMod_v1\ru_loading_patch.bin")
    ap.add_argument("--out", default=r"D:\Games\GTA.6.Recomp-InsaneRamZes\Game\mgv_voice\loading_patch.pak")
    args = ap.parse_args()

    idx = json.load(open(args.index, "r", encoding="utf-8"))
    if idx.get("format") != "raw-ranges-1":
        print(f"ERROR: unexpected format {idx.get('format')}", file=sys.stderr)
        return 1

    target_size = int(idx["file_size"])
    ranges = sorted(idx["ranges"], key=lambda r: int(r["off"]))
    prev_end = 0
    for r in ranges:
        off = int(r["off"])
        sz = int(r["size"])
        if off < prev_end or sz <= 0 or off + sz > target_size:
            print(f"ERROR: invalid/overlapping range {r['name']} off={off} size={sz}", file=sys.stderr)
            return 1
        prev_end = off + sz

    hdr_size = 24 + len(ranges) * 24
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)

    with open(args.bin, "rb") as f_in, open(args.out, "wb") as f_out:
        f_out.write(struct.pack("<4sIQII", b"MGVP", 1, target_size, len(ranges), 0))
        pak_off = hdr_size
        table = bytearray()
        for r in ranges:
            off = int(r["off"])
            sz = int(r["size"])
            table += struct.pack("<QIIQ", off, sz, 0, pak_off)
            pak_off += sz
        f_out.write(table)

        for r in ranges:
            f_in.seek(int(r["payload_off"]))
            chunk = f_in.read(int(r["size"]))
            if len(chunk) != int(r["size"]):
                print(f"ERROR: short read for {r['name']}", file=sys.stderr)
                return 1
            got_sha = hashlib.sha256(chunk).hexdigest()
            if got_sha != r["sha_new"]:
                print(f"ERROR: sha256 mismatch for {r['name']}: {got_sha} != {r['sha_new']}", file=sys.stderr)
                return 1
            f_out.write(chunk)

    print(f"OK: {args.out} ({len(ranges)} ranges, {pak_off} bytes, target data.rpf={target_size})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
