"""Generate the winmm.dll proxy (exports + MASM jump stubs) from the system winmm.dll.

    python -I tools/gen_winmm_proxy.py   -> src/winmm.def, src/winmm_stubs.asm, src/winmm_names.inc
"""
import os
import pefile

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
pe = pefile.PE(r"C:\Windows\System32\winmm.dll", fast_load=True)
pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"]])
exps = []
for e in pe.DIRECTORY_ENTRY_EXPORT.symbols:
    name = e.name.decode() if e.name else None
    exps.append((e.ordinal, name))
exps.sort()

with open(os.path.join(HERE, "src", "winmm.def"), "w", newline="\r\n") as f:
    f.write("LIBRARY winmm\nEXPORTS\n")
    for i, (o, n) in enumerate(exps):
        if n:
            f.write(f"    {n}=mgv_stub_{i} @{o}\n")
        else:
            f.write(f"    mgv_noname_{o}=mgv_stub_{i} @{o} NONAME\n")

with open(os.path.join(HERE, "src", "winmm_stubs.asm"), "w", newline="\r\n") as f:
    f.write("EXTERN mgv_winmm_ptrs:QWORD\n.code\n")
    for i, _ in enumerate(exps):
        f.write(f"mgv_stub_{i} PROC\n    jmp qword ptr [mgv_winmm_ptrs + {i * 8}]\nmgv_stub_{i} ENDP\n")
    f.write("END\n")

with open(os.path.join(HERE, "src", "winmm_names.inc"), "w", newline="\n") as f:
    f.write(f"#define MGV_WINMM_COUNT {len(exps)}\n")
    f.write("static const struct { unsigned short ordinal; const char *name; } k_winmm_exports[MGV_WINMM_COUNT] = {\n")
    for o, n in exps:
        f.write(f'    {{{o}, {"nullptr" if not n else chr(34) + n + chr(34)}}},\n')
    f.write("};\n")
print(len(exps), "exports,", sum(1 for _, n in exps if not n), "by ordinal only")
