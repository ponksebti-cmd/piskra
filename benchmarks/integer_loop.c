#include <stdio.h>

int main(void) {
    long long acc = 0;
    int i = 0;
    while (i < 1000000) {
        acc = (acc + (long long)i * 3) % 1000000007;
        ++i;
    }
    printf("%lld\n", acc);
    return 0;
}
