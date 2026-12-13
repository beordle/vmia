// Repeatedly create short-lived threads while earlier host pthreads are still
// returning from the guest. Leave no delay between joining a batch and starting
// the next one, so the worker has to recycle its dispatch stacks.
#include <pthread.h>
#include <stdio.h>

enum { THREADS = 6, ROUNDS = 64 };

static void *finish(void *token) { return token; }

int main(void) {
    pthread_t threads[THREADS];
    unsigned tokens[ROUNDS][THREADS];
    for (unsigned round = 0; round < ROUNDS; ++round) {
        for (unsigned i = 0; i < THREADS; ++i) {
            int error = pthread_create(&threads[i], NULL, finish, &tokens[round][i]);
            if (error) {
                fprintf(stderr, "create round %u thread %u failed with %d\n", round, i, error);
                return 1;
            }
        }
        for (unsigned i = 0; i < THREADS; ++i) {
            void *result = NULL;
            int error = pthread_join(threads[i], &result);
            if (error || result != &tokens[round][i]) {
                fprintf(stderr, "join round %u thread %u returned %d or the wrong token\n", round, i, error);
                return 2;
            }
        }
    }
    return 0;
}
