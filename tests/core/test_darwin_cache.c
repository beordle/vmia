#include "abi/darwin/cache.h"
#include "check.h"

int main(void) {
    enum { READ = 1, WRITE = 2, EXECUTE = 4, PAGE = 0x4000 };
    static const DarwinCacheFileMapping mappings[] = {
        {.address = 0x10000, .size = 2 * PAGE, .max_prot = READ | EXECUTE, .init_prot = READ | EXECUTE},
        {.address = 0x18000, .size = PAGE, .file_offset = 2 * PAGE, .max_prot = READ | WRITE, .init_prot = READ},
    };
    const size_t count = sizeof(mappings) / sizeof(*mappings);
    const uint64_t signed_limit = 3 * PAGE;
    const CacheMapping text = {
        .address = mappings[0].address, .size = mappings[0].size,
        .max_prot = READ | EXECUTE, .init_prot = READ | EXECUTE,
    };
    CHECK(darwin_cache_text_mapping(&text, mappings, count, signed_limit));

    CacheMapping subrange = text;
    subrange.address += PAGE;
    subrange.file_offset = PAGE;
    subrange.size = PAGE;
    CHECK(darwin_cache_text_mapping(&subrange, mappings, count, signed_limit));

    CacheMapping request = text;
    request.file_offset = PAGE;
    CHECK(!darwin_cache_text_mapping(&request, mappings, count, signed_limit));
    request = text;
    request.size += PAGE;
    CHECK(!darwin_cache_text_mapping(&request, mappings, count, signed_limit));
    CHECK(!darwin_cache_text_mapping(&text, mappings, count, PAGE));
    request = text;
    request.slide_size = PAGE;
    CHECK(!darwin_cache_text_mapping(&request, mappings, count, signed_limit));
    request = text;
    request.max_prot |= WRITE;
    CHECK(!darwin_cache_text_mapping(&request, mappings, count, signed_limit));
    request = text;
    request.address = mappings[1].address;
    request.file_offset = mappings[1].file_offset;
    request.size = PAGE;
    CHECK(!darwin_cache_text_mapping(&request, mappings, count, signed_limit));
    return check_result();
}
