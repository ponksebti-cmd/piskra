#include <stdio.h>
#include <string.h>
typedef struct { const char *key; int value; } Entry;
static int get(Entry *e, const char *key) { return strcmp(e->key,key)==0 ? e->value : 0; }
int main(void) { Entry m={"v",7}; long long s=0; for(int i=0;i<500000;i++) s+=get(&m,"v"); printf("%lld\n",s); }
