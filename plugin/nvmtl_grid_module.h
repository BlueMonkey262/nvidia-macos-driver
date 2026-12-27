/* Large, independent compute kernels can use the same compiled pipeline for
 * every 1D grid, including the last, partially occupied group. Only accept
 * the translator's fixed 64x1x1 defaults and dispatch push-constant ABI. */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint32_t *nvmtl_grid_module(const uint32_t *w, size_t words, size_t *out_words)
{
    if (words < 5 || w[0] != 0x07230203 || !w[3] || w[3] > 0x3ffff0) return NULL;
    const uint32_t bound = w[3];
    uint8_t *dep = calloc(bound, 1);
    if (!dep) return NULL;
    uint32_t *out = NULL;
    size_t entry = 0;
    uint32_t gid = 0, pc = 0, wg = 0, spec[4] = {0}, defaults = 0;
    // linearize.rs adds a false specialization flag and selects
    // between emulated and hardware invocation IDs. This pipeline
    // never specializes that flag, so only the false arm is live.
    uint32_t flag = 0, flag3 = 0, dim[3] = {0};
    uint32_t u = 0, vec = 0, boolean = 0, zero = 0, pcptr = 0;
    uint32_t void_type = 0, fn_type = 0, pcstruct = 0, block = 0;
    uint32_t input_ptr = 0, push_ptr = 0;
    int have_gid = 0;
    int in_function = 0;
    for (size_t i = 5; i < words;) {
        const uint32_t *p = w+i;
        unsigned n = p[0] >> 16, op = p[0] & 65535;
        if (!n || n > words-i) goto done;
        i += n;
        switch (op) {
        case 17: // Capabilities. GroupNonUniform alone permits the lane ID.
            if (n != 2) goto done;
            switch (p[1]) {
            case 1: case 11: case 22: case 39: case 61: case 6033:
            case 5347: case 5302: case 5307: break;
            default: goto done;
            }
            break;
        case 15: // OpEntryPoint
            if (entry || n < 5 || p[1] != 5 || p[3] != 0x6e69616d || p[4]) goto done;
            entry = i-n;
            break;
        case 16: case 331: case 73: case 74: case 75: // modes, decoration groups
        case 224: case 225: goto done;
        case 71:
            if (n < 3 || p[1] >= bound) goto done;
            if (p[2] == 1) {
                if (n != 4 || p[3] >= 4 || spec[p[3]]) goto done;
                spec[p[3]] = p[1];
                dep[p[1]] = 1;
            } else if (p[2] == 11) {
                if (n != 4) goto done;
                if (p[3] == 28) gid = p[1];
                else dep[p[1]] = 1;
                if (p[3] == 25) wg = p[1];
            }
            break;
        case 72:
            if (n >= 4 && p[3] == 11) goto done;
            break;
        case 20: if (n == 2) boolean = p[1]; break;
        case 21: if (n == 4 && p[2] == 32 && !p[3]) u = p[1]; break;
        case 23: if (n == 4 && p[2] == u && p[3] == 3) vec = p[1]; break;
        case 30:
            if (n == 14 && p[2] == u) pcstruct = p[1];
            break;
        case 32:
            if (n != 4) goto done;
            if (p[2] == 1 && p[3] == vec) input_ptr = p[1];
            if (p[2] == 9 && p[3] == u) pcptr = p[1];
            if (p[2] == 9 && p[3] == pcstruct) push_ptr = p[1];
            break;
        case 43: if (n == 4 && p[1] == u && !p[3]) zero = p[2]; break;
        case 49:
            if (n != 3 || p[2] != spec[3]) goto done;
            flag = p[2];
            break;
        case 50:
            if (n != 4 || p[1] != u) goto done;
            for (unsigned j = 0; j < 3; j++)
                if (p[2] == spec[j] && p[3] == (j ? 1u : 64u)) defaults |= 1u << j;
            break;
        case 51:
            if (n != 6 || p[2] >= bound) goto done;
            if (flag && p[3] == flag && p[4] == flag && p[5] == flag)
                flag3 = p[2];
            else if (p[2] == wg && !memcmp(p+3, flag ? dim : spec, sizeof dim))
                block = p[2];
            else if (memcmp(p+3, spec, sizeof dim)) goto done;
            dep[p[2]] = 1;
            break;
        case 52:
            if (n < 6 || p[2] >= bound || !flag) goto done;
            if (p[3] == 169 && n == 7 && p[4] == flag) {
                for (unsigned j = 0; j < 3; j++)
                    if (p[6] == spec[j]) dim[j] = p[2];
            } else if (p[3] != 132) goto done;
            dep[p[2]] = 1;
            break;
        case 59:
            if (n < 4 || n > 5 || p[3] == 4) goto done; // Workgroup storage
            if (p[2] == gid && p[1] == input_ptr && p[3] == 1) have_gid = 1;
            if (p[3] == 9 && p[1] == push_ptr) pc = p[2];
            break;
        case 54:
            in_function = 1;
            if (entry && n == 5 && p[2] == w[entry+2]) {
                void_type = p[1];
                fn_type = p[4];
            }
            break;
        }
        if ((op >= 333 && op <= 366) || (op >= 259 && op <= 271)) goto done;
        // The translator also loads unused builtins. Follow only pure,
        // straight-line calculations. Anything observable rejects the path.
        if (op == 169 && n == 6 && flag && (p[3] == flag || p[3] == flag3)) {
            if (p[2] >= bound || p[5] >= bound) goto done;
            dep[p[2]] = dep[p[5]];
        }
        if (in_function && (op == 80 || op == 137 || op == 61 || op == 81 || op == 113 || op == 128 ||
                            op == 132 || op == 134 || op == 194 || op == 199)) {
            if (n < 4 || p[2] >= bound) goto done;
            if (op == 61 && n != 4 && p[3] < bound && dep[p[3]]) goto done;
            for (unsigned k = 3; k < n; k++)
                if (p[k] < bound && dep[p[k]]) dep[p[2]] = 1;
        }
    }
    if (!entry || !have_gid || !gid || !pc || !block || defaults != 7 || !u || !vec || !boolean ||
        !zero || !pcptr || !void_type || !fn_type || !input_ptr || !push_ptr) goto done;

    // Check all uses after propagation so even a phi on a back edge is seen.
    int offset_ok = 0;
    for (size_t i = 5; i < words;) {
        const uint32_t *p = w+i;
        unsigned n = p[0] >> 16, op = p[0] & 65535;
        i += n;
        if (op == 72 && n == 5 && p[1] == pcstruct && !p[2] && p[3] == 35 && !p[4])
            offset_ok = 1;
        if (op == 59 && n == 5 && p[4] < bound && dep[p[4]]) goto done;
        if (op == 251 && n >= 3) { // Only the selector is an ID of a value.
            if (p[1] < bound && dep[p[1]]) goto done;
            continue;
        }
        if (op == 169 && n == 6 && flag && (p[3] == flag || p[3] == flag3)) continue;
        if (op == 49 || op == 52 || op == 80 || op == 137) continue;
        if (op == 5 || op == 6 || op == 15 || op == 71 || op == 72 || op == 43 ||
            op == 50 || op == 51 || op == 59 || op == 61 || op == 81 || op == 113 ||
            op == 128 || op == 132 || op == 134 || op == 194 || op == 199) continue;
        for (unsigned k = 1; k < n; k++)
            if (p[k] < bound && dep[p[k]]) goto done;
    }
    if (!offset_ok) goto done;
    // Wrap main instead of inserting blocks into its CFG (including phi edges).
    const uint32_t b = bound;
    const uint32_t wrapper[] = {
        0x50036, void_type, b, 0, fn_type, // OpFunction
        0x200f8, b+1,
        0x4003d, vec, b+2, gid,
        0x50051, u, b+3, b+2, 0,
        0x50041, pcptr, b+4, pc, zero,
        0x4003d, u, b+5, b+4,
        0x500b0, boolean, b+6, b+3, b+5, // OpULessThan
        0x300f7, b+9, 0,
        0x400fa, b+6, b+7, b+9,
        0x200f8, b+7,
        0x40039, void_type, b+8, w[entry+2],
        0x200f9, b+9,
        0x200f8, b+9,
        0x100fd, 0x10038,
    };
    out = malloc(words*4 + sizeof wrapper);
    if (out) {
        memcpy(out, w, words*4);
        memcpy(out+words, wrapper, sizeof wrapper);
        out[3] = b+10;
        out[entry+2] = b;
        *out_words = words + sizeof wrapper/4;
    }
done:
    free(dep);
    return out;
}
