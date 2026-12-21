"""Per-user invisible watermark tool for winmm.dll / libSceRandom.sprx and voices.idx.

Usage:
  python -I watermark.py inspect <file>
  python -I watermark.py stamp --in <bin> --out <bin> --user-id <id> --key <secret> [--note <str>] [--idx-in <voices.idx> --idx-out <out.idx>]
  python -I watermark.py verify --key <secret> [--dll <path>] [--template <clean.dll>] [--idx <voices.idx>]
"""
import argparse
import datetime
import hashlib
import os
import secrets
import shutil
import struct
import sys
import zlib

WM_TEMPLATE = bytes([
    0x8B, 0x19, 0xE4, 0x52, 0x73, 0xA0, 0x3D, 0xC6,
    0x41, 0x9F, 0x0E, 0xD8, 0x65, 0x2B, 0xF4, 0x17,
    0xA9, 0x5C, 0x82, 0x30, 0xDE, 0x67, 0x14, 0x9B,
    0x03, 0x7E, 0xC5, 0x48, 0xB1, 0x26, 0x8D, 0xF0,
    0x5A, 0xC3, 0x1E, 0x74, 0x98, 0x0B, 0x62, 0xED,
    0x35, 0x84, 0xD9, 0x20, 0xAF, 0x46, 0x1C, 0x77,
    0xC8, 0x51, 0x96, 0x0A, 0xE3, 0x3B, 0x6F, 0x82,
    0x15, 0xBD, 0x44, 0x79, 0x2E, 0xA1, 0xF6, 0x0C,
])

WM_MAGIC = 0x574D3156  # "V1MW"
IDX_MAGIC_U16 = 0x574D  # "MW"
DECOY_TEMPLATE = b"MGV_DECOY_ID_SLOT_000000"
DECOY_SLOT_LEN = 32


def pe_sections(data: bytes):
    if len(data) < 0x40 or data[:2] != b"MZ":
        return None
    lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if lfanew + 0x18 > len(data) or data[lfanew:lfanew + 4] != b"PE\x00\x00":
        return None
    num_sec = struct.unpack_from("<H", data, lfanew + 6)[0]
    opt_size = struct.unpack_from("<H", data, lfanew + 20)[0]
    sec_off = lfanew + 24 + opt_size
    out = []
    for i in range(num_sec):
        off = sec_off + i * 40
        if off + 40 > len(data):
            break
        name = data[off:off + 8].rstrip(b"\x00").decode("latin1", "replace")
        raw_size, raw_ptr = struct.unpack_from("<II", data, off + 16)
        out.append((name, raw_ptr, raw_size))
    return out


def pe_update_checksum(buf: bytearray) -> None:
    if len(buf) < 0x40 or buf[:2] != b"MZ":
        return
    lfanew = struct.unpack_from("<I", buf, 0x3C)[0]
    if lfanew + 0x5C > len(buf) or buf[lfanew:lfanew + 4] != b"PE\x00\x00":
        return
    csum_off = lfanew + 24 + 64
    struct.pack_into("<I", buf, csum_off, 0)
    try:
        import pefile
        pe = pefile.PE(data=bytes(buf), fast_load=True)
        csum = pe.generate_checksum()
    except Exception:
        # Standard PE checksum: 16-bit folded sum + file length
        n = len(buf)
        padded = bytes(buf) + (b"\x00" if (n & 1) else b"")
        s = 0
        for (w,) in struct.iter_unpack("<H", padded):
            s += w
            s = (s & 0xFFFF) + (s >> 16)
        s = (s & 0xFFFF) + (s >> 16)
        csum = (s + n) & 0xFFFFFFFF
    struct.pack_into("<I", buf, csum_off, csum)


def bin_keystream(key: bytes, nonce: bytes) -> bytes:
    b0 = hashlib.sha256(key + nonce + b"\x00").digest()
    b1 = hashlib.sha256(key + nonce + b"\x01").digest()
    return b0 + b1[:16]


def idx_keystream(key: bytes, nonce4: bytes) -> bytes:
    return hashlib.sha256(key + b"IDX1" + nonce4).digest()[:16]


def xor_bytes(a: bytes, b: bytes) -> bytes:
    return bytes(x ^ y for x, y in zip(a, b))


def encrypt_bin_payload(key: bytes, user_id: int, ts_utc: int, flags: int, note: str) -> bytes:
    nonce = secrets.token_bytes(16)
    note_b = note.encode("utf-8", "replace")[:20].ljust(20, b"\x00")
    head44 = struct.pack("<IQQI20s", WM_MAGIC, user_id, ts_utc, flags, note_b)
    crc = zlib.crc32(head44) & 0xFFFFFFFF
    plain = head44 + struct.pack("<I", crc)
    ct = xor_bytes(plain, bin_keystream(key, nonce))
    return nonce + ct


def try_decrypt_bin(key: bytes, block64: bytes):
    if len(block64) != 64:
        return None
    nonce, ct = block64[:16], block64[16:]
    plain = xor_bytes(ct, bin_keystream(key, nonce))
    magic, user_id, ts_utc, flags, note_b, crc = struct.unpack("<IQQI20sI", plain)
    if magic != WM_MAGIC:
        return None
    if (zlib.crc32(plain[:44]) & 0xFFFFFFFF) != crc:
        return None
    note = note_b.split(b"\x00", 1)[0].decode("utf-8", "replace")
    return {"user_id": user_id, "ts_utc": ts_utc, "flags": flags, "note": note}


def encrypt_idx_payload(key: bytes, user_id: int, ts_utc: int) -> bytes:
    nonce = secrets.token_bytes(4)
    head14 = struct.pack("<QIH", user_id, ts_utc & 0xFFFFFFFF, IDX_MAGIC_U16)
    crc16 = zlib.crc32(head14) & 0xFFFF
    plain = head14 + struct.pack("<H", crc16)
    ct = xor_bytes(plain, idx_keystream(key, nonce))
    return nonce + ct


def try_decrypt_idx(key: bytes, block20: bytes):
    if len(block20) != 20:
        return None
    nonce, ct = block20[:4], block20[4:]
    plain = xor_bytes(ct, idx_keystream(key, nonce))
    user_id, ts_u32, magic, crc16 = struct.unpack("<QIHH", plain)
    if magic != IDX_MAGIC_U16:
        return None
    if (zlib.crc32(plain[:14]) & 0xFFFF) != crc16:
        return None
    return {"user_id": user_id, "ts_utc": ts_u32}


def cmd_inspect(args) -> int:
    data = open(args.file, "rb").read()
    pos = data.find(WM_TEMPLATE)
    if pos < 0:
        print(f"NOT FOUND: watermark template not present in {args.file}")
        return 1
    sec_name = ""
    secs = pe_sections(data)
    if secs:
        for name, raw_ptr, raw_size in secs:
            if raw_ptr <= pos < raw_ptr + raw_size:
                sec_name = f" (section {name})"
                break
    print(f"FOUND: template at offset 0x{pos:x}{sec_name}")
    d_pos = data.find(DECOY_TEMPLATE)
    if d_pos >= 0:
        print(f"DECOY: template at offset 0x{d_pos:x}")
    else:
        u_pos = data.find(b"MGV_USER_ID=")
        if u_pos >= 0:
            raw = data[u_pos:u_pos + DECOY_SLOT_LEN].split(b"\x00", 1)[0].decode("ascii", "replace")
            print(f"DECOY: stamped {raw!r} at offset 0x{u_pos:x}")
    return 0


def cmd_stamp(args) -> int:
    key = args.key.encode("utf-8")
    ts_utc = int(datetime.datetime.now(datetime.timezone.utc).timestamp())

    data = bytearray(open(args.inp, "rb").read())
    pos = data.find(WM_TEMPLATE)
    if pos < 0:
        print(f"ERROR: watermark template not found in {args.inp}", file=sys.stderr)
        return 1
    if data.find(WM_TEMPLATE, pos + 1) >= 0:
        print(f"ERROR: multiple watermark templates found in {args.inp}", file=sys.stderr)
        return 1

    if not args.no_signed:
        payload = encrypt_bin_payload(key, args.user_id, ts_utc, 0, args.note or "")
        data[pos:pos + 64] = payload

    if not args.no_public:
        d_pos = data.find(DECOY_TEMPLATE)
        if d_pos >= 0:
            decoy_str = args.decoy if args.decoy else (f"MGV_USER_ID={args.user_id:06d}"[:18] + "...")
            decoy_bytes = decoy_str.encode("ascii", "replace")[:DECOY_SLOT_LEN - 1].ljust(DECOY_SLOT_LEN, b"\x00")
            data[d_pos:d_pos + DECOY_SLOT_LEN] = decoy_bytes
            print(f"Stamped decoy: {decoy_str!r} at offset 0x{d_pos:x}")

    pe_update_checksum(data)

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(data)
    print(f"Stamped binary: {args.out} (offset=0x{pos:x}, user_id={args.user_id}, ts={ts_utc})")

    if args.idx_in:
        idx_out = args.idx_out or args.idx_in
        if os.path.abspath(args.idx_in) != os.path.abspath(idx_out):
            os.makedirs(os.path.dirname(os.path.abspath(idx_out)), exist_ok=True)
            shutil.copy2(args.idx_in, idx_out)
        with open(idx_out, "r+b") as f:
            hdr = f.read(32)
            if len(hdr) < 32 or hdr[:4] != b"MGV1" or struct.unpack_from("<I", hdr, 4)[0] != 1:
                print(f"ERROR: invalid MGV1 header in {idx_out}", file=sys.stderr)
                return 1
            f.seek(12)
            f.write(encrypt_idx_payload(key, args.user_id, ts_utc))
        print(f"Stamped voices.idx: {idx_out} (user_id={args.user_id})")
    return 0


def fmt_ts(ts: int) -> str:
    return datetime.datetime.fromtimestamp(ts, tz=datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC")


def cmd_verify(args) -> int:
    key = args.key.encode("utf-8")
    found_any = False

    if args.dll:
        data = open(args.dll, "rb").read()
        hit = None
        if args.template:
            tpl = open(args.template, "rb").read()
            pos = tpl.find(WM_TEMPLATE)
            if pos >= 0 and pos + 64 <= len(data):
                res = try_decrypt_bin(key, data[pos:pos + 64])
                if res:
                    hit = (pos, res)
        else:
            secs = pe_sections(data)
            ranges = [(rp, rp + rs) for name, rp, rs in secs if name in (".rdata", ".rodata")] if secs else []
            if not ranges:
                ranges = [(0, len(data))]
            for lo, hi in ranges:
                lo = (lo + 15) & ~15
                for off in range(lo, min(hi, len(data)) - 63, 16):
                    res = try_decrypt_bin(key, data[off:off + 64])
                    if res:
                        hit = (off, res)
                        break
                if hit:
                    break
        if hit:
            off, res = hit
            found_any = True
            print(f"DLL MATCH: user_id={res['user_id']} ts={fmt_ts(res['ts_utc'])} note={res['note']!r} offset=0x{off:x}")
        else:
            print(f"DLL NO MATCH: {args.dll}")

    if args.idx:
        with open(args.idx, "rb") as f:
            hdr = f.read(32)
        if len(hdr) == 32 and hdr[:4] == b"MGV1":
            res = try_decrypt_idx(key, hdr[12:32])
            if res:
                found_any = True
                print(f"IDX MATCH: user_id={res['user_id']} ts={fmt_ts(res['ts_utc'])}")
            else:
                print(f"IDX NO MATCH: {args.idx}")
        else:
            print(f"IDX INVALID HEADER: {args.idx}")

    return 0 if found_any else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="MGV watermark tool")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ins = sub.add_parser("inspect", help="Check watermark template slot in binary")
    p_ins.add_argument("file")

    p_st = sub.add_parser("stamp", help="Stamp user_id into binary (and optionally voices.idx)")
    p_st.add_argument("--in", dest="inp", required=True)
    p_st.add_argument("--out", required=True)
    p_st.add_argument("--user-id", type=int, required=True)
    p_st.add_argument("--key", required=True)
    p_st.add_argument("--note", default="")
    p_st.add_argument("--decoy", default="")
    p_st.add_argument("--no-signed", action="store_true")
    p_st.add_argument("--no-public", action="store_true")
    p_st.add_argument("--idx-in", default="")
    p_st.add_argument("--idx-out", default="")

    p_vf = sub.add_parser("verify", help="Verify/extract user_id from binary or voices.idx")
    p_vf.add_argument("--key", required=True)
    p_vf.add_argument("--dll", default="")
    p_vf.add_argument("--template", default="")
    p_vf.add_argument("--idx", default="")

    args = ap.parse_args()
    if args.cmd == "inspect":
        return cmd_inspect(args)
    if args.cmd == "stamp":
        return cmd_stamp(args)
    if args.cmd == "verify":
        return cmd_verify(args)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
