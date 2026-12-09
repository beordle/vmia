# macOS SDK declaration stubs

Zig ships most macOS libc headers. The remaining declarations used by the runtime
are available here for checks B and G. `tools/check_build.sh` adds this directory
with `-isystem` when `MACOS_SDK` is unset.

The files declare only what the runtime uses, with the prototypes and constant values of
the macOS SDK. They exist for type checking; real builds always use the SDK through
`xcrun clang` in `runtime/tools/build_macos.sh`. When the runtime starts using another declaration from
one of these headers, check B fails and the declaration is added here.
