"""The status line of NVRMLegacy (kexts/NVRMLegacy/nvrml_status.h): missing values are left out, odd answers of the RM are not
passed on, and a short buffer never cuts a pair in half."""
import os, shutil, subprocess, tempfile, unittest

CC = ["xcrun", "clang"] if shutil.which("xcrun") else ["cc"]
INC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "kexts/NVRMLegacy")
SRC = r'''
#include <stdio.h>
#include <string.h>
#include "nvrml_status.h"
int main(void) {
  NvrmlStatus s; memset(&s, 0, sizeof s); char b[320], t[24];
  nvrml_st_print(&s, b, sizeof b); puts(b);
  nvrml_st_percent(&s, NVRML_ST_LOAD, 0); nvrml_st_percent(&s, NVRML_ST_ENC, 101); nvrml_st_set(&s, NVRML_ST_MW, 40668);
  nvrml_st_pstate(&s, 0); nvrml_st_pstate(&s, 3); nvrml_st_print(&s, b, sizeof b); puts(b);
  nvrml_st_pstate(&s, 1u << 8); nvrml_st_link(&s, 0x00406d03u | 16u << 4, 0x1043); nvrml_st_print(&s, b, sizeof b); puts(b);
  nvrml_st_link(&s, 0xffffffffu, 0xffff); nvrml_st_print(&s, b, sizeof b); puts(b);
  unsigned n = nvrml_st_print(&s, t, sizeof t); printf("%u %s\n", n, t);
  for (int k = 0; k < NVRML_ST_COUNT; k++) nvrml_st_set(&s, k, 0xffffffffu);
  printf("%d\n", nvrml_st_print(&s, b, sizeof b) == strlen(b) && strstr(b, " maxlanes=4294967295") != 0);
  return 0; }
'''


class NvrmlStatus(unittest.TestCase):
    def test_line(self):
        with tempfile.TemporaryDirectory() as t:
            s, e = os.path.join(t, "p.c"), os.path.join(t, "p")
            with open(s, "w") as f:
                f.write(SRC)
            subprocess.run([*CC, "-Wall", "-Werror", "-I", INC, "-o", e, s], check=True)
            out = subprocess.run([e], capture_output=True, text=True, check=True).stdout.splitlines()
        full = "v=1 load=0 mw=40668 pstate=8 gen=3 lanes=4 maxgen=3 maxlanes=16"
        self.assertEqual(out, ["v=1", "v=1 load=0 mw=40668", full, full, "19 v=1 load=0 mw=40668", "1"])


if __name__ == "__main__":
    unittest.main()
