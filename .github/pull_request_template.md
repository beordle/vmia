## Summary

<!-- Briefly describe what changed and why. -->

## Verification

- [ ] `moon run vmia:check-quick` (layout rules, ASan unit tests, JS syntax, guest GLES)
- [ ] Host/target live tests (list exact commands run below)
- [ ] Explicitly note any target that was **compiled only** and not executed live

```sh
# Commands run and key results (include native comparison if performance-related)
```

## Architecture Checklist

- [ ] Linux semantics live in `runtime/core/` (not patched in a single host worker)
- [ ] New `.c` files are registered in `runtime/sources.txt`
- [ ] Builds cleanly with `-Wall -Wextra -Werror`
- [ ] Design notes or tests updated where applicable (see [AGENTS.md](../AGENTS.md))
