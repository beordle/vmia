#ifndef ELF_RUNTIME_ARCH_INLINE_SITE_H
#define ELF_RUNTIME_ARCH_INLINE_SITE_H

// Inline target sites, the policy both translators share (refactor/perf-shadow.md, steps 9 and 14).
// An indirect branch of code the guest cannot change compares its target with the first one it
// took, which a direct branch the engine links then reaches without a lookup. The engine learns
// that first target, and counts every other target the site takes, through a stub of the site's
// own; a site that takes others SHADOW_INLINE_MISSES times, or whose first target cannot be
// linked, has its compare skipped for good, so that a site of many targets (an interpreter's
// dispatch) costs no compare that the host mispredicts, only what the lookup alone did.
#define SHADOW_INLINE_MISSES 4

#endif
