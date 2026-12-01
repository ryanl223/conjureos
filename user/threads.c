// Threads, as an ordinary Linux program uses them: creation and joining,
// a mutex under contention, a condition variable, and thread-local storage.
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define THREADS 8
#define ROUNDS  50000

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t turn_changed = PTHREAD_COND_INITIALIZER;
static long counter, unlocked_sum[THREADS];
static int turn;
static __thread int mine;
static sem_t done;

static void *count(void *arg) {
    int id = (int)(long)arg;
    mine = id * 100;
    for (int i = 0; i < ROUNDS; i++) {
        pthread_mutex_lock(&lock);
        counter++;
        pthread_mutex_unlock(&lock);
        unlocked_sum[id] += i & 1;
    }
    return (void *)(long)(mine + 1);
}

// Two threads take turns, each waiting for the other to hand over.
static void *ping(void *arg) {
    int me = (int)(long)arg;
    for (int i = 0; i < 1000; i++) {
        pthread_mutex_lock(&lock);
        while (turn != me) pthread_cond_wait(&turn_changed, &lock);
        turn = !me;
        pthread_cond_signal(&turn_changed);
        pthread_mutex_unlock(&lock);
    }
    sem_post(&done);
    return NULL;
}

static void *sleeper(void *arg) {
    (void)arg;
    usleep(200000);
    return (void *)7;
}

int main(void) {
    pthread_t t[THREADS];
    for (long i = 0; i < THREADS; i++)
        if (pthread_create(&t[i], NULL, count, (void *)i) != 0) { perror("threads: pthread_create"); return 1; }
    long local_total = 0;
    for (int i = 0; i < THREADS; i++) {
        void *result;
        pthread_join(t[i], &result);
        local_total += (long)result;
    }
    printf("threads: %d threads counted to %ld (expected %d)\n", THREADS, counter, THREADS * ROUNDS);
    printf("threads: thread-local values came back as %ld (expected %d)\n", local_total, 100 * (THREADS * (THREADS - 1) / 2) + THREADS);

    sem_init(&done, 0, 0);
    pthread_t a, b;
    pthread_create(&a, NULL, ping, (void *)0);
    pthread_create(&b, NULL, ping, (void *)1);
    sem_wait(&done);
    sem_wait(&done);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    printf("threads: two threads took 1000 turns each\n");

    // A wait with a time limit that runs out, and a join that has to wait.
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 100 * 1000000;
    if (until.tv_nsec >= 1000000000) until.tv_sec++, until.tv_nsec -= 1000000000;
    pthread_mutex_lock(&lock);
    turn = 5;
    int timed_out = pthread_cond_timedwait(&turn_changed, &lock, &until);
    pthread_mutex_unlock(&lock);
    pthread_t s;
    void *slept;
    pthread_create(&s, NULL, sleeper, NULL);
    pthread_join(s, &slept);
    printf("threads: timed wait %s; sleeping thread returned %ld\n", timed_out ? "ran out as it should" : "did NOT time out", (long)slept);
    return counter == THREADS * ROUNDS ? 0 : 1;
}
