#!/usr/bin/env python3
"""kexts/NVRMLegacy/nvrml_objs.h, the bridge's table of RM objects, against a plain model of it.

usage: test_nvrml_objs.py"""
import pathlib, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
# the address sanitizer where the compiler has its library (clang does; not every gcc)
SAN = ['-fsanitize=address,undefined']
if subprocess.run(['c++', *SAN, '-x', 'c++', '-', '-o', '/dev/null'], input=b'int main(){}', capture_output=True).returncode: SAN = []
SRC = r'''
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <random>
static long live;
static void *nvrml_objs_alloc(size_t n) { live++; return calloc(1, n); }
static void nvrml_objs_free(void *p, size_t) { live--; free(p); }
#include "nvrml_objs.h"
typedef std::pair<uint32_t, uint32_t> K; struct V { uint32_t parent, cls; };
static int fails; static void arm(const char *n, bool ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", n); fails += !ok; }
static void mdrop(std::map<K, V> &m, uint32_t c, uint32_t h) {
    std::set<uint32_t> gone{h}; bool more = true;
    if (!h) { for (auto i = m.begin(); i != m.end();) i = i->first.first == c ? m.erase(i) : ++i; return; }
    m.erase({c, h});
    while (more) { more = false; for (auto i = m.begin(); i != m.end();) if (i->first.first == c && gone.count(i->second.parent)) { gone.insert(i->first.second); i = m.erase(i); more = true; } else ++i; }
}
static bool same(NvrmlObjs &o, std::map<K, V> &m) {
    if (o.count() != m.size()) return false;
    for (auto &e : m) { NvrmlObj *x = o.find(e.first.first, e.first.second); if (!x || x->parent != e.second.parent || x->cls != e.second.cls) return false; }
    return true;
}
int main() {
    NvrmlObjs o; std::map<K, V> m; std::mt19937 r(7); bool ok = true;
    arm("empty: nothing found, drops do nothing", !o.find(1, 1) && (o.drop(1, 1), o.drop(1, 0), true));
    for (int n = 0; n < 60000 && ok; n++) {
        uint32_t c = 0xc1d00000 + r() % 3, h = 1 + r() % 4000;
        if (r() % 100 < 62) {
            uint32_t p = r() % 5 ? 1 + r() % 40 : 1 + r() % 4000; if (p == h) p = c;
            if (!m.count({c, p})) p = c;   // the RM makes nothing below an object that does not exist
            // the RM refuses an object below itself, so the model never makes a ring
            for (uint32_t q = p, k = 0; k < 64; k++) { auto i = m.find({c, q}); if (i == m.end()) break; q = i->second.parent; if (q == h) { p = c; break; } }
            if (!o.room()) { ok = false; break; }
            o.add(c, h, p, h & 0xffff); m[{c, h}] = {p, h & 0xffff};
        } else if (r() % 2000 == 0) { o.drop(c, 0); mdrop(m, c, 0); }
        else { o.drop(c, h); mdrop(m, c, h); }
        if (n % 500 == 0) ok = same(o, m);
    }
    arm("60000 random allocations and frees match the model", ok && same(o, m));
    o.clear(); m.clear(); arm("clear gives the memory back", live == 0 && o.count() == 0);
    o.room(); o.add(9, 1, 9, 0x80); bool all = true;
    for (uint32_t i = 2; i < 200002; i++) { all &= o.room(); o.add(9, i, 1, 0x40); }
    arm("200000 objects below one device", all && o.count() == 200001);
    for (uint32_t i = 2; i < 100002; i++) o.drop(9, i);
    arm("half of them freed one by one, the others stay", o.count() == 100001 && !o.find(9, 100001) && o.find(9, 100002));
    o.drop(9, 1); arm("freeing the device forgets all of it", o.count() == 0);
    bool full = false; for (uint32_t i = 1; i < 2000000; i++) { if (!o.room()) { full = true; break; } o.add(9, i, 9, 1); }
    arm("there is an upper limit", full && o.count() < (1u << 20));
    { NvrmlObjs d; d.room(); d.add(7, 1, 7, 0x80); d.add(7, 2, 1, 0xc06f); d.add(7, 3, 2, 0xc1b0); d.add(7, 4, 1, 0xc06f); d.add(7, 5, 4, 0xc097);
      arm("a decoder's channel is told from another channel and another client's",
          d.below(7, 2, 0xb0) && !d.below(7, 4, 0xb0) && !d.below(8, 2, 0xb0) && !d.below(7, 1, 0xb0) && !d.below(7, 0, 0xb0));
      d.room(); d.add(7, 6, 1, 0xc06f); d.add(7, 8, 6, 0xc1b0);
      const uint32_t a = d.above(7, 0xb0, 0), b = d.above(7, 0xb0, 1);
      arm("a client's decoder channels are listed, each once", (a == 2 || a == 6) && (b == 2 || b == 6) && a != b && !d.above(7, 0xb0, 2) && !d.above(8, 0xb0, 0));
      d.drop(7, 3); arm("and no longer once the decoder is freed", !d.below(7, 2, 0xb0)); d.clear(); }
    o.clear(); printf("%d failed\n", fails); return fails != 0;
}'''
with tempfile.TemporaryDirectory() as d:
    c, b = pathlib.Path(d) / 't.cpp', pathlib.Path(d) / 't'
    c.write_text(SRC)
    subprocess.run(['c++', '-std=c++17', '-O1', '-g', '-Wall', '-Werror', *SAN, '-I', str(ROOT / 'kexts/NVRMLegacy'), str(c), '-o', str(b)], check=True)
    sys.exit(subprocess.run([str(b)]).returncode)
