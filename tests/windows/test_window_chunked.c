// A chunked guest window on Windows (window_cases.h): 16 MiB chunks, a 2 GiB arena, and a chunk far
// beyond it that gets its slot as the guest maps there.
#include "window_cases.h"

int main(void) { return run_window_cases("chunked:2:24", 1); }
