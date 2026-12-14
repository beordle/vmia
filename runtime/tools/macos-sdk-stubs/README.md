# macOS SDK declaration stubs

Zig ships most macOS libc headers. The remaining declarations used by the runtime
are available here for checks B and G. `tools/check_build.sh` adds this directory
with `-isystem` when `MACOS_SDK` is unset.

The files declare only what the runtime uses, with the prototypes and constant values of
the macOS SDK. Builds on a Mac use the SDK through `xcrun clang` in `runtime/tools/build_macos.sh`;
the release's cross build on Linux (`tools/build_macos_cross.sh`) compiles against these. When the runtime starts using another declaration from
one of these headers, check B fails and the declaration is added here.

`Frameworks/*.framework/*.tbd` are link stubs, written for VMIA and not taken from Apple's SDK: each
holds the framework's install name and only the symbols VMIA calls. `tools/build_macos_cross.sh`
links the release's macOS vmia against them on Linux (refactor/51-release.md), and check G runs it,
so a symbol missing from one fails G; add it to the framework's file.
