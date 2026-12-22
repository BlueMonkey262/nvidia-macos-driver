"""How NVRMLegacy talks to the 387 RM (kexts/NVRMLegacy/nvrml_abi387.h).

The header is pure, so it is compiled and run here: each control that changed size is put into the old layout and back,
requests the old layout cannot express are refused, and generated handles are never 0. A mutant that leaves the
preemption modes where the new layout has them must fail. With LEGACYRM_RESMAN=<NVDAResmanWeb binary> the old sizes are
also compared with NVIDIA's command tables."""
import os, re, shutil, struct, subprocess, tempfile, unittest

CC = ["xcrun", "clang"] if shutil.which("xcrun") else ["cc"]
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
HDR = os.path.join(ROOT, "kexts/NVRMLegacy/nvrml_abi387.h")
SRC = r'''
#include <stdio.h>
#include "nvrml_abi387.h"
static uint8_t b[256];
static uint32_t u(int o) { uint32_t v; memcpy(&v, b + o, 4); return v; }
static void set(int o, uint32_t v) { memcpy(b + o, &v, 4); }
int main(void) {
  const NvrmlCtrl *c = nvrml_ctrl_find(0x20801211u);
  for (int i = 0; i < 18; i++) set(i * 4, 100 + i);
  set(88, 7); set(92, 9);
  printf("bind ok %d", nvrml_ctrl_to_old(c, b));
  printf(" old %u %u %u", u(68), u(72), u(76));
  nvrml_ctrl_from_old(c, b);
  printf(" back %u %u %u %u %u\n", u(68), u(72), u(84), u(88), u(92));
  set(80, 1); printf("bind-extra-buffer %d", nvrml_ctrl_to_old(c, b)); printf(" %u\n", u(88));
  c = nvrml_ctrl_find(0xa06f0103u);
  memset(b, 0, sizeof b); b[0] = 1; printf("sched %d", nvrml_ctrl_to_old(c, b)); printf(" size %u", c->old);
  b[1] = 1; printf(" skip %d\n", nvrml_ctrl_to_old(c, b));
  c = nvrml_ctrl_find(0x20800110u);
  memset(b, 0xff, sizeof b); printf("name %d", nvrml_ctrl_to_old(c, b)); printf(" flags %u\n", u(0));
  c = nvrml_ctrl_find(0x906f0106u);
  memset(b, 0xee, sizeof b); nvrml_ctrl_from_old(c, b); printf("fault %#x %#x %#x\n", u(40), u(44), u(100));
  printf("unknown %d\n", nvrml_ctrl_find(0x2080122au) != 0);
  printf("gr %d %d %d %d\n", nvrml_gr_index(0), nvrml_gr_index(12), nvrml_gr_index(0x20), nvrml_gr_index(0x21));
  printf("sysmem %#x %#x %#x %#x\n", nvrml_sysmem_flags(1u << 29, 0), nvrml_sysmem_flags(2u << 29, 0),
         nvrml_sysmem_flags(1u << 29 | 2u << 27, 0), nvrml_sysmem_flags(1u << 29, 1u << 2));
  uint32_t w[16]; for (uint32_t n = 0; n < 16; n++) w[n] = n;
  nvrml_memparams_to_old(w); printf("mem %u %u %u %u %u", w[5], w[6], w[7], w[11], w[12]);
  nvrml_memparams_from_old(w); printf(" back %u %u %u %u %u\n", w[5], w[6], w[10], w[11], w[12]);
  int zero = 0; for (uint32_t n = 0; n < 0x20001; n++) zero += nvrml_handle(n) == 0;
  printf("handles %d %d\n", zero, nvrml_handle(1) != nvrml_handle(2));
  return 0; }
'''


def run(hdr_text):
    with tempfile.TemporaryDirectory() as t:
        with open(os.path.join(t, "nvrml_abi387.h"), "w") as f:
            f.write(hdr_text)
        s, e = os.path.join(t, "p.c"), os.path.join(t, "p")
        with open(s, "w") as f:
            f.write(SRC)
        subprocess.run([*CC, "-Wall", "-Werror", "-I", t, "-o", e, s], check=True)
        return subprocess.run([e], capture_output=True, text=True, check=True).stdout


class NvrmlAbi387(unittest.TestCase):
    def setUp(self):
        with open(HDR) as f:
            self.text = f.read()

    def check(self, out):
        self.assertIn("bind ok 1 old 117 7 9 back 117 0 0 7 9\n", out)
        self.assertIn("bind-extra-buffer 0 7\n", out)
        self.assertIn("sched 1 size 1 skip 0\n", out)
        self.assertIn("name 1 flags 0\n", out)
        self.assertIn("fault 0xeeeeeeee 0 0\n", out)
        self.assertIn("unknown 0\n", out)
        self.assertIn("handles 0 1\n", out)
        self.assertIn("mem 5 0 6 10 12 back 5 6 10 0 12\n", out)
        self.assertIn("gr -1 9 29 -1\n", out)
        self.assertIn("sysmem 0x40001010 0x40002010 0x40001000 0x40041010\n", out)

    def test_layouts(self):
        self.check(run(self.text))

    def test_mutant_modes_not_moved_fails(self):
        anchor = "        memmove(b + 72, b + 88, 8);\n"
        self.assertEqual(self.text.count(anchor), 1)
        with self.assertRaises(AssertionError):
            self.check(run(self.text.replace(anchor, "")))

    @unittest.skipUnless(os.environ.get("LEGACYRM_RESMAN"), "LEGACYRM_RESMAN not set")
    def test_sizes_match_nvidias_tables(self):
        with open(os.environ["LEGACYRM_RESMAN"], "rb") as f:
            d = f.read()
        rows = re.findall(r"\{ 0x([0-9a-f]{8})u, *(\d+), *(\d+) \}", self.text)
        self.assertEqual(len(rows), 13)
        for cmd, _, old in rows:
            key, sizes, at = struct.pack("<I", int(cmd, 16)), set(), -1
            while (at := d.find(key, at + 1)) >= 0:
                if at % 8 or at + 24 > len(d):
                    continue
                size, _, _, handler = struct.unpack_from("<IIIQ", d, at + 4)   # command, size, flags, rights, handler
                if 0 < handler < 0x400000 and size < 0x10000:
                    sizes.add(size)
            self.assertEqual(sizes, {int(old)}, cmd)


if __name__ == "__main__":
    unittest.main()
