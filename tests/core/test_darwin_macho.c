#include "abi/darwin/macho.h"
#include "check.h"

#include <string.h>

static void word(unsigned char *at, uint32_t value) { memcpy(at, &value, sizeof(value)); }
static void big_word(unsigned char *at, uint32_t value) { word(at, __builtin_bswap32(value)); }

int main(void) {
    enum { PAGE = 4096, SEGMENT = 32, SIGNATURE = SEGMENT + 72, DIRECT = PAGE + 20, DIR_SIZE = 80 };
    unsigned char file[DIRECT + DIR_SIZE] = {0};
    word(file, 0xfeedfacf);
    word(file + 4, 0x0100000c); // CPU_TYPE_ARM64
    word(file + 12, 6); // MH_DYLIB
    word(file + 16, 2);
    word(file + 20, 88);
    word(file + SEGMENT, 0x19); // LC_SEGMENT_64
    word(file + SEGMENT + 4, 72);
    word(file + SEGMENT + 32, PAGE);
    word(file + SEGMENT + 48, PAGE);
    word(file + SEGMENT + 56, 5);
    word(file + SEGMENT + 60, 5);
    word(file + SIGNATURE, 0x1d); // LC_CODE_SIGNATURE
    word(file + SIGNATURE + 4, 16);
    word(file + SIGNATURE + 8, PAGE);
    word(file + SIGNATURE + 12, 20 + DIR_SIZE);
    big_word(file + PAGE, 0xfade0cc0u);
    big_word(file + PAGE + 4, 20 + DIR_SIZE);
    big_word(file + PAGE + 8, 1);
    big_word(file + PAGE + 16, 20);
    big_word(file + DIRECT, 0xfade0c02u);
    big_word(file + DIRECT + 4, DIR_SIZE);
    big_word(file + DIRECT + 8, 0x20100);
    big_word(file + DIRECT + 16, 48);
    big_word(file + DIRECT + 28, 1);
    big_word(file + DIRECT + 32, PAGE);
    file[DIRECT + 36] = 32;
    file[DIRECT + 37] = 2;
    file[DIRECT + 39] = 12;

    // The declarative ranges are tested here. Signature authentication belongs to the host.
    CHECK(darwin_macho_library_text(file, sizeof(file), 0, PAGE));
    CHECK(darwin_macho_library_text(file, sizeof(file), PAGE / 2, PAGE / 2));
    CHECK(!darwin_macho_library_text(file, sizeof(file), PAGE, 1));
    CHECK(!darwin_macho_library_text(file, sizeof(file) - 1, 0, PAGE));
    big_word(file + DIRECT + 32, PAGE - 1);
    CHECK(!darwin_macho_library_text(file, sizeof(file), 0, PAGE));
    big_word(file + DIRECT + 32, PAGE);
    big_word(file + DIRECT + 44, 48); // A scatter table needs its own coverage validation.
    CHECK(!darwin_macho_library_text(file, sizeof(file), 0, PAGE));
    big_word(file + DIRECT + 44, 0);
    word(file + SEGMENT + 56, 7);
    CHECK(!darwin_macho_library_text(file, sizeof(file), 0, PAGE));
    return check_result();
}
