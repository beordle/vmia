#ifndef ELF_RUNTIME_HOST_WASM_HOME_H
#define ELF_RUNTIME_HOST_WASM_HOME_H

// The first worker of vmia-mt.wasm is the embedder's: the page's network and its GPU are objects of
// that worker's JavaScript, which no other can call (refactor/34-wasm.md, "Several workers"). A
// backend that reaches them asks here where it runs. In vmia.wasm there is one worker, the first.
// The worker (worker/wasm_*.c) provides both.

// Whether this is the first worker.
int wasm_at_home(void);
// Something waits for the first worker (a stream to close, a wait to look at): it steps soon.
void wasm_home_wanted(void);

#endif
