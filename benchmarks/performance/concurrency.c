#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define JOBS 4
#define ITERATIONS 2000001LL
#define MODULUS 1000000007LL

typedef struct {
    int64_t seed;
    int64_t result;
} Job;

static int64_t work(int64_t seed) {
    int64_t acc = 0;
    for (int64_t i = 1; i <= ITERATIONS; ++i)
        acc = (acc + (i + seed) * 3) % MODULUS;
    return acc;
}

static void *worker(void *opaque) {
    Job *job = (Job *)opaque;
    job->result = work(job->seed);
    return NULL;
}

int main(int argc, char **argv) {
    int64_t total = 0;
    if (argc > 1) {
        pthread_t threads[JOBS];
        Job jobs[JOBS];
        int started = 0;
        for (int k = 0; k < JOBS; ++k) {
            jobs[k].seed = k + 1;
            int error = pthread_create(&threads[k], NULL, worker, &jobs[k]);
            if (error) {
                fprintf(stderr, "pthread_create: %s\n", strerror(error));
                for (int j = 0; j < started; ++j) pthread_join(threads[j], NULL);
                return 1;
            }
            ++started;
        }
        for (int k = 0; k < JOBS; ++k) {
            int error = pthread_join(threads[k], NULL);
            if (error) { fprintf(stderr, "pthread_join: %s\n", strerror(error)); return 1; }
            total += jobs[k].result;
        }
    } else {
        for (int64_t seed = 1; seed <= JOBS; ++seed) total += work(seed);
    }
    printf("%" PRId64 "\n", total);
    return 0;
}
