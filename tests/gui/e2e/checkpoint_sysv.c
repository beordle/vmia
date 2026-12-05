#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>

static void require(int ok, const char *operation) {
    if (!ok) {
        perror(operation);
        exit(1);
    }
}

int main(void) {
    const key_t shm_key = 0x514a, sem_key = 0x514b;
    long page = sysconf(_SC_PAGESIZE);
    int shm = shmget(shm_key, page + 16, IPC_CREAT | IPC_EXCL | 0600);
    require(shm >= 0, "shmget");
    int sem = semget(sem_key, 2, IPC_CREAT | IPC_EXCL | 0600);
    require(sem >= 0 && semctl(sem, 1, SETVAL, 3) == 0, "semget and SETVAL");
    volatile uint8_t *rw = shmat(shm, NULL, 0);
    volatile uint8_t *ro = shmat(shm, NULL, SHM_RDONLY);
    require(rw != (void *)-1 && ro != (void *)-1 && rw != ro, "shmat");
    rw[0] = 31;
    rw[page] = 83;
    rw[2 * page - 1] = 42;
    require(mprotect((void *)(rw + page), page, PROT_READ) == 0, "split writable attachment");
    require(ro[0] == 31 && ro[page] == 83, "initial alias");
    printf("System V ready pid=%d\n", getpid());
    fflush(stdout);
    for (unsigned i = 0; i < 300 && access("/root/continue", F_OK); ++i) {
        struct timespec delay = {.tv_nsec = 50000000};
        nanosleep(&delay, NULL);
    }
    require(!access("/root/continue", F_OK), "restore marker");
    require(shmget(shm_key, page + 16, 0600) == shm, "same shm id");
    require(semget(sem_key, 2, 0600) == sem && semctl(sem, 1, GETVAL) == 3, "same sem id and value");
    struct sembuf decrement = {.sem_num = 1, .sem_op = -1, .sem_flg = IPC_NOWAIT};
    require(semop(sem, &decrement, 1) == 0 && semctl(sem, 1, GETVAL) == 2, "restored semaphore operation");
    require(rw[0] == 31 && rw[page] == 83 && ro[page] == 83 && ro[2 * page - 1] == 42,
            "preserved bytes in both aliases and at the end of a mapped page");
    rw[0] = 67;
    require(ro[0] == 67, "live aliases after restore");
    require(mprotect((void *)ro, page, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
            "read-only attach remains read-only");
    struct shmid_ds info;
    require(shmctl(shm, IPC_STAT, &info) == 0 && info.shm_nattch == 2, "restored attachment count");
    require(shmdt((void *)ro) == 0 && shmdt((void *)rw) == 0, "detach restored views");
    require(shmctl(shm, IPC_STAT, &info) == 0 && info.shm_nattch == 0, "detach updates attachment count");
    require(shmctl(shm, IPC_RMID, NULL) == 0 && semctl(sem, 0, IPC_RMID) == 0, "remove restored objects");
    printf("System V resumed pid=%d\n", getpid());
    return 0;
}
