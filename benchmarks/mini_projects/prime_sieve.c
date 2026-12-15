#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
int main(void) {
    const int n=120000; unsigned char *prime=malloc((size_t)n+1);
    if(!prime)return 2;
    for(int i=0;i<=n;i++)prime[i]=1;
    prime[0]=prime[1]=0;
    for(int p=2;p<=n/p;p++)if(prime[p])for(int m=p*p;m<=n;m+=p)prime[m]=0;
    long count=0; long long sum=0;
    for(int i=0;i<=n;i++)if(prime[i]){count++;sum+=i;}
    printf("%ld %lld\n",count,sum); free(prime); return 0;
}
