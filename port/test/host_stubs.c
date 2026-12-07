/* Host-side test harness stubs for port/src/asset_swap.c (see run_asset_tests.sh). */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

void osSyncPrintf(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}

/* N64 record sizes in words (sizepropdef in loadobjectmodel.c). */
static const int s_sizes[49] = {
    [1] = 64, [2] = 2, [3] = 32, [4] = 33, [5] = 32, [6] = 0x3b, [7] = 0x21, [8] = 0x22,
    [9] = 7, [10] = 0x40, [11] = 0x95, [12] = 32, [13] = 0x36, [14] = 3, [17] = 32,
    [18] = 3, [19] = 4, [20] = 0x2d, [21] = 0x22, [22] = 4, [23] = 4, [24] = 1, [25] = 2,
    [26] = 2, [27] = 2, [28] = 2, [29] = 2, [30] = 4, [31] = 1, [32] = 4, [33] = 5,
    [34] = 1, [35] = 4, [36] = 32, [37] = 10, [38] = 4, [39] = 0x2c, [40] = 0x2d,
    [42] = 32, [43] = 32, [44] = 5, [45] = 0x38, [46] = 7, [47] = 37,
};
int sizepropdef_game(unsigned char *pdef)
{
    int t = pdef[3];
    return (t < 49 && s_sizes[t]) ? s_sizes[t] : 1;
}
