#!/usr/bin/env python3
"""The address table kept up to date slot by slot equals the one computed from every slot, for random binding changes."""
import pathlib, re, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
vk = (root / 'plugin/nvmtl_vk.c').read_text()
def func(start):
    i = vk.index(start); return vk[i:vk.index('\n}\n', i) + 3]
# every place that writes a slot must report it: a new one has to be looked at, then added here
writes = [l for l in vk.split('\n') if re.search(r'(\bsl->|s\[set\]\[[^\]]+\]\.)(address|size|kind|off|h) *=[^=]', l)]
assert len(writes) == 4, writes
marks = vk.count('nvmtl_tab_changed(t, set,'); assert marks == 4, marks
src = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define NVMTL_NBUF 32
#define NVMTL_NTEX 128
#define NVMTL_NBIND 256
enum { NVMTL_SLOT_NONE, NVMTL_SLOT_BUF, NVMTL_SLOT_TEX, NVMTL_SLOT_SAMP };
typedef struct { uint8_t kind; void *h; size_t off; size_t size; uint64_t address; } nvmtl_slot;
typedef struct { nvmtl_slot s[2][NVMTL_NBIND]; uint64_t tab[2][NVMTL_NBUF + NVMTL_NTEX], tabold[2][(NVMTL_NBUF + NVMTL_NTEX + 63) / 64], tabnone[2]; } nvmtl_bindtable;
''' + func('static inline void nvmtl_tab_changed(') + func('static void nvmtl_table_update(') + r'''
static void check(nvmtl_bindtable *t, uint32_t w, uint64_t none) {
    nvmtl_table_update(t, w, none);
    for (unsigned i = 0; i < NVMTL_NBUF; i++) { nvmtl_slot *s = &t->s[w][i]; assert(t->tab[w][i] == (s->kind == NVMTL_SLOT_BUF ? s->address + s->off : none)); }
    for (unsigned i = 0; i < NVMTL_NTEX; i++) { nvmtl_slot *s = &t->s[w][NVMTL_NBUF + i]; assert(t->tab[w][NVMTL_NBUF + i] == (s->kind == NVMTL_SLOT_TEX && s->h ? (uint64_t)s->size : 0)); }
}
int main(void) {
    nvmtl_bindtable *t = calloc(1, sizeof *t); uint64_t none = 0x1000; srandom(7);
    check(t, 0, 0); check(t, 0, none); check(t, 1, none);
    for (int n = 0; n < 200000; n++) {
        uint32_t w = random() & 1, b = random() % NVMTL_NBIND; nvmtl_slot *s = &t->s[w][b];
        s->kind = random() & 3; s->h = (void *)(uintptr_t)(random() % 3 * 8); s->off = random() % 4096; s->size = random() % 9999; s->address = random();
        nvmtl_tab_changed(t, w, b);
        if (random() % 5000 == 0) none += 0x1000;
        if (random() % 4 == 0) check(t, random() & 1, none);
    }
    check(t, 0, none); check(t, 1, none); puts("PASS: 200000 random slot changes, moved stand-in, both stages");
}
'''
with tempfile.TemporaryDirectory() as d:
    p = pathlib.Path(d); (p / 't.c').write_text(src)
    subprocess.run(['cc', '-O1', '-Wall', '-Wno-unused-function', str(p / 't.c'), '-o', str(p / 't')], check=True)
    subprocess.run([str(p / 't')], check=True)
