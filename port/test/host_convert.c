/* Host test driver: run the 3DS converter on one N64 file.
   usage: host_convert <kind> <in.bin> <out.bin> [numSwitches numTextures]
   kind: name passed to port_fix_loaded_file (e.g. "UsetupcradZ"), or
   "model" (then numSwitches/numTextures are needed). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void port_fix_loaded_file(const char *name, void *data, unsigned size);
void port_fix_model(void *data, int numSwitches, int numTextures);
void port_fix_bg_primary(void *data, unsigned size);

int main(int argc, char **argv)
{
    FILE *f = fopen(argv[2], "rb");
    unsigned char *buf;
    long size;
    if (!f) return 1;
    fseek(f, 0, SEEK_END); size = ftell(f); fseek(f, 0, SEEK_SET);
    buf = calloc(1, size + 16);
    fread(buf, 1, size, f); fclose(f);
    if (strcmp(argv[1], "model") == 0)
    {
        port_fix_loaded_file("Cmodel", buf, size);
        port_fix_model(buf, atoi(argv[4]), atoi(argv[5]));
    }
    else if (strcmp(argv[1], "bg") == 0)
        port_fix_bg_primary(buf, size);
    else
        port_fix_loaded_file(argv[1], buf, size);
    f = fopen(argv[3], "wb");
    fwrite(buf, 1, size, f); fclose(f);
    return 0;
}
