#include <stdio.h>
int main(void) { long long acc=0; for (int i=0; i<5000000; ++i) acc=(acc+(long long)i*3)%1000000007; printf("%lld\n",acc); }
