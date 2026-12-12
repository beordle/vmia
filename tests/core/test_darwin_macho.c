#include "abi/darwin/macho.h"
#include "check.h"
#include "core/util/sha256.h"

#include <stdlib.h>
#include <string.h>

static void word(unsigned char *at, uint32_t value) { memcpy(at, &value, sizeof(value)); }
static void big_word(unsigned char *at, uint32_t value) { word(at, __builtin_bswap32(value)); }

static void check_boolean_entitlement(void) {
    unsigned char blob[] = {
        0xfa, 0xde, 0x71, 0x72, 0, 0, 0, 23,
        0x70, 13, 2, 1, 1, 0xb0, 8, 0x30, 6, 0x0c, 1, 'k', 1, 1, 0xff,
    };
    CHECK(darwin_der_entitlement_enabled(blob, sizeof(blob), "k"));
    CHECK(!darwin_der_entitlement_enabled(blob, sizeof(blob), "kk"));
    CHECK(!darwin_der_entitlement_enabled(blob, sizeof(blob) - 1, "k"));
    blob[sizeof(blob) - 1] = 0;
    CHECK(!darwin_der_entitlement_enabled(blob, sizeof(blob), "k"));
    blob[sizeof(blob) - 1] = 0xff;
    blob[18] = 2; // A key claiming two bytes must not consume the boolean's tag.
    CHECK(!darwin_der_entitlement_enabled(blob, sizeof(blob), "k"));
}

static void check_der_entitlements(void) {
    enum { PAGE = 4096, SEGMENT = 32, SIGNATURE = SEGMENT + 72, ENTRY = SIGNATURE + 16, BUILD = ENTRY + 24,
           SUPER_HEADER = 28, DIRECT = PAGE + SUPER_HEADER, HASH_OFFSET = 44 + 7 * SHA256_DIGEST_BYTES,
           DER = DIRECT + HASH_OFFSET, DER_SIZE = 12, SUPER_SIZE = DER + DER_SIZE - PAGE };
    unsigned char file[DER + DER_SIZE] = {0};
    word(file, 0xfeedfacfu);
    word(file + 4, 0x0100000c); // CPU_TYPE_ARM64
    word(file + 12, DARWIN_MH_EXECUTE);
    word(file + 16, 4);
    word(file + 20, 144);
    word(file + SEGMENT, 0x19); // LC_SEGMENT_64
    word(file + SEGMENT + 4, 72);
    word(file + SEGMENT + 32, PAGE);
    word(file + SEGMENT + 48, PAGE);
    word(file + SEGMENT + 56, 5);
    word(file + SEGMENT + 60, 5);
    word(file + SIGNATURE, 0x1d); // LC_CODE_SIGNATURE
    word(file + SIGNATURE + 4, 16);
    word(file + SIGNATURE + 8, PAGE);
    word(file + SIGNATURE + 12, SUPER_SIZE);
    word(file + ENTRY, 0x80000028u); // LC_MAIN
    word(file + ENTRY + 4, 24);
    word(file + ENTRY + 8, 256);
    word(file + BUILD, 0x32); // LC_BUILD_VERSION
    word(file + BUILD + 4, 32);
    word(file + BUILD + 8, 7); // PLATFORM_IOSSIMULATOR
    word(file + BUILD + 20, 1);
    big_word(file + PAGE, 0xfade0cc0u);
    big_word(file + PAGE + 4, SUPER_SIZE);
    big_word(file + PAGE + 8, 2);
    big_word(file + PAGE + 16, SUPER_HEADER);
    big_word(file + PAGE + 20, 7);
    big_word(file + PAGE + 24, DER - PAGE);
    big_word(file + DIRECT, 0xfade0c02u);
    big_word(file + DIRECT + 4, HASH_OFFSET);
    big_word(file + DIRECT + 16, HASH_OFFSET);
    big_word(file + DIRECT + 24, 7);
    file[DIRECT + 36] = SHA256_DIGEST_BYTES;
    file[DIRECT + 37] = 2; // SHA-256
    big_word(file + DER, 0xfade7172u);
    big_word(file + DER + 4, DER_SIZE);
    sha256(file + DER, DER_SIZE, file + DIRECT + 44);

    for (int tampered = 0; tampered < 2; ++tampered) {
        ElfImage plan = {0};
        DarwinExecutable info = {0};
        CHECK_EQ(darwin_macho_plan(file, sizeof(file), DARWIN_MH_EXECUTE, &plan, &info), 0);
        CHECK_EQ(info.build_platform, 7);
        CHECK(info.has_cdhash);
        CHECK_EQ(info.der_entitlements_size, tampered ? 0 : DER_SIZE);
        CHECK_EQ(info.der_entitlements_offset, tampered ? 0 : DER);
        free(plan.regions);
        free(plan.file_segments);
        file[DER + DER_SIZE - 1] ^= 1;
    }
}

int main(void) {
    check_boolean_entitlement();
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
    check_der_entitlements();
    return check_result();
}
