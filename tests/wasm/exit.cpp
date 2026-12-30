// The ways out of a native wasm32 C++ program (tests/wasm/native_wasm_exit.mjs), each past a handler that would take it.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <vector>

// Large enough that a copy of the program's memory in the kernel's shows.
static std::vector<char> ballast(64 << 20, 1);

static void out(const char *how)
{
    try {
        if (!strcmp(how, "exit"))
            _Exit(7);
        if (!strcmp(how, "abort"))
            abort();
        if (!strcmp(how, "trap"))
            __builtin_trap();
    } catch (...) {
        puts("caught");
    }
    if (!strcmp(how, "terminate"))
        []() noexcept { throw std::runtime_error("no handler"); }();
}

int main(int argc, char **argv)
{
    if (!strcmp(argv[1], "main"))
        out(argv[2]);
    else
        std::thread(out, argv[2]).join();
    puts("still here");
    return ballast[size_t(argc)];
}
