#include <pthread.h>
#include <stdio.h>

#define ITERATIONS 2000001L
#define MODULUS 1000000007L

typedef struct {
    long seed;
    long result;
} Job;

static long work(long seed) {
    long acc = 0;
    for (long i = 1; i <= ITERATIONS; ++i)
        acc = (acc + (i + seed) * 3) % MODULUS;
    return acc;
}

static void *worker(void *opaque) {
    Job *job = (Job *)opaque;
    job->result = work(job->seed);
    return NULL;
}

int main(int argc, char **argv) {
    long total = 0;
    if (argc > 1) {
        pthread_t threads[4];
        Job jobs[4];
        for (long k = 0; k < 4; ++k) {
            jobs[k].seed = k + 1;
            pthread_create(&threads[k], NULL, worker, &jobs[k]);
        }
        for (int k = 0; k < 4; ++k) {
            pthread_join(threads[k], NULL);
            total += jobs[k].result;
        }
    } else {
        for (long seed = 1; seed <= 4; ++seed) total += work(seed);
    }
    printf("%ld\n", total);
    return 0;
}
