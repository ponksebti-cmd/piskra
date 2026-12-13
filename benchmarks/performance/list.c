#include <stdio.h>
#include <stdlib.h>
int main(void) { int n=60000; int *x=malloc((size_t)n*sizeof *x); if(!x)return 2; for(int i=0;i<n;i++) x[i]=i%97; long long s=0; for(int i=0;i<n;i++) s+=x[i]; printf("%lld\n",s); free(x); }
