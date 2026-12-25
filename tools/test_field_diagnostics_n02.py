#!/usr/bin/env python3
"""Field-log lines that settle two open causes, checked in the source text (the kext cannot run here).

  boot hold release (#25): carries uptime and cap-timer wait, so a log shows whether the display armed before or after
  the registry went quiet.
  mach port ownership (#384 class, #623, #686): the plugin returns the right task_identity_token_get_task_port handed it, once,
  and one right for each thread that task_threads listed.

usage: test_field_diagnostics_n02.py [repo root]"""
import pathlib, re, sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += 0 if ok else 1


nvrm = (root / 'kexts/NVRM/NVRM.cpp').read_text()
i = nvrm.index('void NVRM::releaseBootHold(')
body = nvrm[i:nvrm.index('\n}\n', i)]
check('the boot hold release line carries uptime and the cap-timer wait',
      'nv_pm_now_ms()' in body and 'fHoldWaitedMs' in body and 'at uptime' in body)

sites = []
for f in list((root / 'plugin').glob('*.[mhc]')) + list((root / 'plugin').glob('*.mm')):
    for n, l in enumerate(f.read_text(errors='replace').splitlines(), 1):
        if 'mach_port_deallocate' in l:
            sites.append(f'{f.name}:{n}')
objs = (root / 'plugin/NVMTLObjects.m').read_text()
j = objs.index('static void nvmtl_hold_named(')
held = objs[j:objs.index('\n}\n', j)]
check('the plugin gives back ports in two places only: the owner check and the thread list',
      len(sites) == 2 and held.count('mach_port_deallocate') == 1, ', '.join(sites))
check('the thread list is given back once per thread, then the list itself',
      held.index('task_threads(') < held.index('mach_port_deallocate(mach_task_self(), all[i])') < held.index('vm_deallocate('))
h = (root / 'plugin/NVMTLObjects.h').read_text()
j = h.index('static inline kern_return_t nvmtl_owner_check(')
fn = h[j:h.index('\n}\n', j)]
check('it deallocates the port only after the get call succeeded (one right in, one out)',
      fn.index('!= KERN_SUCCESS) return') < fn.index('mach_port_deallocate'))
print('FAILED' if fails else 'all ok')
sys.exit(1 if fails else 0)
