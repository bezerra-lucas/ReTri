// A complete file read can skip clearing the output. Partial or failed reads still zero their gaps.
#include "test_host_fs.h"

int main(int argc, char **argv) {
    assert(argc == 2);
    char path[1200];
    snprintf(path, sizeof path, "%s/base.bin", argv[1]);
    put_file(path, 0x31, 64);

    RomfsLayoutFile file = {ROMFS_DATA_START + 16, 64, path};
    uint8_t tables[8];
    memset(tables, 0x53, sizeof tables);
    g_base.files = &file;
    g_base.nfiles = 1;
    g_base.tables_off = file.start + file.size + 8;
    g_base.tables_size = sizeof tables;
    g_base.tables = tables;

    uint8_t out[80];
    memset(out, 0xaa, sizeof out);
    assert(base_pread(out, 64, file.start) == 64);
    for (int i = 0; i < 64; i++) assert(out[i] == 0x31);
    assert(out[64] == 0xaa);

    assert(base_pread(out, sizeof out, file.start - 4) == (ssize_t)sizeof out);
    for (int i = 0; i < 80; i++) {
        uint8_t expected = i < 4 ? 0 : i < 68 ? 0x31 : i < 76 ? 0 : 0x53;
        assert(out[i] == expected);
    }

    put_file(path, 0x31, 23);
    memset(out, 0xaa, sizeof out);
    assert(base_pread(out, 64, file.start) == -1);
    for (int i = 0; i < 64; i++) assert(out[i] == (i < 23 ? 0x31 : 0));
    assert(out[64] == 0xaa);

    puts("RomFS base read, padding, metadata and short read passed");
}
