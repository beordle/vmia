# macOS SDK declaration stubs

zig ships most macOS libc headers but not these three. `tools/check_build.sh` adds this
directory with `-isystem` (only when `MACOS_SDK` is unset) so that check B also compiles
`macos/darwin_guest.c`, `macos/fixed_native.c`, `macos/jit_alias.c` and `macos/rootfs.c`.

The files declare only what the runtime uses, with the prototypes and constant values of
the macOS SDK. They exist for type checking; real builds always use the SDK through
`xcrun clang` in `runtime/build.sh`. When the runtime starts using another declaration from
one of these headers, check B fails and the declaration is added here.
