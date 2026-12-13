#include <stdio.h>
__attribute__((noinline)) static long long step(long long a, int i) { return a + i % 97; }
int main(void) { long long a=0; for(int i=0;i<300000;i++) a=step(a,i); printf("%lld\n",a); }
