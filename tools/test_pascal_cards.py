#!/usr/bin/env python3
"""Which video engines a Pascal card gets. The encoder asked every card for the P100's copy engine (0xc0b5) although the other
Pascal chips have 0xc1b5, and a GT 1030, which has a decoder and no encoder, got neither. The class table and the ID ranges are
compiled out of the sources and run.

usage: test_pascal_cards.py [repo root]"""
import pathlib, re, shutil, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
rm, vt, gc = ((root / 'vendor/nvenc' / p).read_text() for p in ('src/rm.c', 'vt/nvencvt.c', 'src/gpucopy.c'))
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail and not ok else ''))
    fails += 0 if ok else 1


def function(src, signature):
    i = src.index(signature)
    return src[i:src.index('\n}\n', i) + 3]


header = (root / 'vendor/nvenc/src/rm.h').read_text()
kinds = re.search(r'enum \{ RM_CLS_NVENC[^}]*\};', header).group(0)
gpus = re.search(r'enum \{ GPU_NONE = 0[^}]*\};', vt).group(0)
size = re.search(r'\bcls\[(\d+)\]; bool clsRead', header).group(1)
harness = '''#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef unsigned NvU32; typedef struct { NvU32 cls[%s]; bool clsRead, verbose; int device; } Rm;
typedef struct { NvU32 numClasses, classList[160]; } NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS;
enum { NV_OK = 0, NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2 = 1 };
static NvU32 list[16], count;
static int rm_open(Rm *r) { return count == 0; }
static void rm_close(Rm *r) {}
static int rm_ctrl(Rm *r, int d, int c, NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS *p, size_t n) { p->numClasses = count; memcpy(p->classList, list, sizeof list); return NV_OK; }
%s
%s
%s
%s
%s
%s
static void card(const char *n, unsigned id, NvU32 a, NvU32 b, NvU32 c, NvU32 d)
{
    NvU32 v[] = { a, b, c, d }; count = 0; for (int i = 0; i < 4; i++) if (v[i]) list[count++] = v[i];
    Rm r = { 0 }; printf("%%s %%d %%d %%x\\n", n, gpu_kind_for_device(id) == GPU_PASCAL, pascal_codecs(), rm_class(&r, RM_CLS_COPY));
}
int main(void)
{
    card("P100", 0x15f8, 0xc06f, 0xc1b7, 0xc1b0, 0xc0b5);
    card("GTX1060", 0x1c03, 0xc06f, 0xc1b7, 0xc1b0, 0xc1b5);
    card("GTX1050", 0x1c81, 0xc06f, 0xc2b7, 0xc2b0, 0xc1b5);
    card("GT1030", 0x1d01, 0xc06f, 0, 0xc2b0, 0xc1b5);
    card("noDriver", 0x1c03, 0, 0, 0, 0);
    card("TITANV", 0x1d81, 0xc36f, 0xc3b7, 0xc3b0, 0xc3b5);
}
''' % (size, kinds, gpus, function(rm, 'NvU32 rm_class('), re.search(r'enum \{ PASCAL_ENC[^}]*\};', vt).group(0),
       function(vt, 'static int pascal_codecs('), function(vt, 'static int gpu_kind_for_device('))
cc = shutil.which('cc') or shutil.which('clang')
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d); (d / 't.c').write_text(harness)
    r = subprocess.run([cc, '-w', '-o', str(d / 't'), str(d / 't.c')], capture_output=True, text=True)
    check('the functions compile on their own', r.returncode == 0, r.stderr[-400:])
    out = subprocess.run([str(d / 't')], capture_output=True, text=True).stdout if r.returncode == 0 else ''
got = {l.split()[0]: tuple(l.split()[1:]) for l in out.splitlines()}
for name, want in {'P100': ('1', '3', 'c0b5'), 'GTX1060': ('1', '3', 'c1b5'), 'GTX1050': ('1', '3', 'c1b5'), 'GT1030': ('1', '2', 'c1b5'),
                   'noDriver': ('1', '0', '0'), 'TITANV': ('0', '2', 'c3b5')}.items():
    check(f'{name}: Pascal, encoder + 2 x decoder, copy engine', got.get(name) == want, f'{got.get(name)}, not {want}')
check('the copy channel uses the class of the card', '0xc0b5, &cp' not in gc and 'SET_OBJECT, 1, cls' in gc)
print(f'{fails} failed'); sys.exit(fails != 0)
