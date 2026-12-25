#!/usr/bin/env python3
"""The opt-in unlocked page-off wait lets go of the accelerator lock while it waits for the GPU. While the lock is free
another thread can drop the last reference to the resource, its surface or the accelerator, and the function, then the
family after it returned, read them again: freed memory, and a panic at a restart. All are now retained before the lock is
released and let go by another thread once it has had the lock, which is after the family is done with them."""
import pathlib, subprocess, sys

R = pathlib.Path(__file__).resolve().parents[1]
SRC = "kexts/NVRM/accel/nvrm-accel.cpp"
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({str(detail).strip()[-200:]})" if detail and not ok else ""))
    fails += not ok


def held(src):
    """True when every unlock in pageoff comes after a take() that holds all three, and they are let go behind the lock."""
    a = src.index("void NVResource::pageoff(")
    body = src[a:src.index("\n}\n", a)]
    if "nvFamUnlock(a);" not in body or "if (unlocked) nvFamUnlock(ua);" not in body:
        return None
    later = src[src.index("static void nvLaterRun("):src.index("struct NVHeld")]
    order = [later.find(x) for x in ("nvFamLock(n->accel, false)", "n->res->release()", "nvFamUnlock(n->accel)", "n->surf->release()", "n->accel->release()")]
    return ("!nvFamWalks(a) && heldWait.take(this, surf, a)" in body[:body.index("nvFamUnlock(a);")]
            and "!nvFamWalks(ua) && heldCopy.take(this, surf, ua)" in body[:body.index("nvFamUnlock(ua);")]
            and "res->retain(); n->surf->retain(); a->retain();" in src
            and -1 not in order and order == sorted(order))


new = held((R / SRC).read_text())
arm("the unlocked wait is still in pageoff (the check looked at the right function)", new is not None)
arm("resource, surface and accelerator are held before the lock is released, until the family is done", new is True)
# (the commit before the fix is no longer in the history, so the control is today's source with the fix taken out: the surface is not held)
cur = (R / SRC).read_text()
arm("control: a page-off that unlocks with the surface not held is caught",
    "n->surf->retain(); " in cur and held(cur.replace("n->surf->retain(); ", "")) is False)
src = (R / SRC).read_text()
arm("the unlocked wait is on by default and has a switch", "static int gPoUnlocked = 1;" in src and "nvaccel_pageoff_unlocked_wait, CTLFLAG_RW" in src)
print("FAILED" if fails else "PASS"); sys.exit(1 if fails else 0)
