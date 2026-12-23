# NVIDIA's last web driver for Macs (High Sierra 10.13.6, 17G14042), still served by NVIDIA. Its resource-manager kexts
# drive Maxwell and Pascal cards; NullMoth does not redistribute them - legacyrm_build.sh fetches them from NVIDIA.
LEGACYRM_PKG_NAME=WebDriver-387.10.10.10.40.140.pkg
LEGACYRM_PKG_URL=https://images.nvidia.com/mac/pkg/387/WebDriver-387.10.10.10.40.140.pkg
LEGACYRM_PKG_SHA=a877c0ef81fbbb4d42bee6c1de063fff47d610a5397ffc6ce7617f28269bfe73
LEGACYRM_PKG_SIZE=63950155
# Faults in NVIDIA's kexts on a card without display hardware (Tesla P100), fixed in the local copy only. The RM frees
# its display object while it starts such a card and clears the GPU object's pointer to it (+0x2020), but some code
# still uses it: a page fault as soon as the window server opens the card. Each fix checks the current pointer and
# skips the step when it is empty; cards with a display take the same path as before. One per line, same length:
# kext, file offset, the bytes there now, the bytes to write.
#  1. The last step of starting the GPU sets a flag (+0x1963) through a pointer it read before the object was freed.
#     mov rcx,[r14+0x2020]; jrcxz +7; mov byte [rcx+0x1963],1
#  2. The GP100 connector interrupt: after it is cleared, the handler looks for the connector among the display's 31.
#     The two calls before the search are the same, written shorter to make room for: test r15,r15; je to the end.
#  3. The same in the disconnect interrupt, the next function.
# Two waits that cost far more than what they wait for. After a memory flush (register 0x70000) and a page table flush
# (0x100c80) the HAL calls osSpinLoop, 2000 PAUSE instructions, before it looks again: two thirds of the time it takes to
# make a surface's texture, 5.6 ms for a 1600x1000 window. The call goes to an empty function of the RM instead (the symbol
# number in its relocation, _osSpinLoop -> _bifPostRecovery_STUB), so it looks again at once: 2 ms. Both loops end by the
# RM's own clock, as before. The RM's other waits stay as they are; some of them count their turns.
#  4. The memory flush.  5. The page table flush.
LEGACYRM_FIXES="
NVDAResmanWeb 402322 488b45a84885c07407c6806319000001 498b8e20200000e307c6816319000001
NVDAGP100HalWeb 1449351 4d8bb5d00100004c89ef89de41ff95b8010000ba010000004c89ef89c641ffd64d8bbc2420200000498b842428200000488945c04531f6 4c89ef89de41ff95b80100006a015a4c89ef89c641ff95d00100004d8bbc24202000004d85ff7458498b842428200000488945c04531f6
NVDAGP100HalWeb 1449813 4d8bb5d80100004c89ef89de41ff95b8010000ba010000004c89ef89c641ffd64d8bbc2420200000498b842428200000488945c04531f6 4c89ef89de41ff95b80100006a015a4c89ef89c641ff95d80100004d8bbc24202000004d85ff7458498b842428200000488945c04531f6
NVDAGP100HalWeb 1879780 e707002d f801002d
NVDAGP100HalWeb 1880468 e707002d f801002d
"
