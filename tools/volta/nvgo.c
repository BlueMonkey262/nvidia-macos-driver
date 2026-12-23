/* nvgo: asks NVRM to run its start sequence up to a pass (1 = core only, 2 = start the card). For a kext loaded with -nvrmnogo. Needs root.
 * build: clang -arch x86_64 -O1 -Wall -framework IOKit -o nvgo nvgo.c    run: sudo nvgo 1 */
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    uint64_t pass = argc > 1 ? strtoull(argv[1], NULL, 10) : 0;
    if (pass < 1 || pass > 2) { fprintf(stderr, "usage: nvgo 1|2\n"); return 2; }
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVRM"));
    if (!s) { fprintf(stderr, "nvgo: NVRM is not running on a card\n"); return 3; }
    io_connect_t c = 0;
    kern_return_t r = IOServiceOpen(s, mach_task_self(), 0, &c);
    IOObjectRelease(s);
    if (r) { fprintf(stderr, "nvgo: open 0x%x\n", r); return 4; }
    r = IOConnectCallScalarMethod(c, 0, &pass, 1, NULL, NULL);
    printf("go(%llu) -> 0x%x\n", pass, r);
    IOServiceClose(c);
    return r ? 1 : 0;
}
