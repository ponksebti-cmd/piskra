#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void) { size_t n=0,cap=16; char *s=calloc(cap,1); if(!s)return 2; for(int i=0;i<6000;i++){ if(n+2>cap){cap*=2;char *p=realloc(s,cap);if(!p)return 2;s=p;} s[n++]='x';s[n]=0;} printf("%zu\n",strlen(s));free(s); }
