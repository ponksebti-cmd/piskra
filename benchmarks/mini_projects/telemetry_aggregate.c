#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char *regions[] = {"north", "south", "east", "west", "north-east", "north-west", "south-east", "south-west", "central", "coastal", "rural", "urban"};
static uint64_t hash(const char *s) { uint64_t h=1469598103934665603ULL; while(*s){h^=(unsigned char)*s++;h*=1099511628211ULL;} return h; }
int main(void) {
    enum { CAP=32, N=240000 };
    const char *keys[CAP]={0}; long counts[CAP]={0};
    long long weighted=0; int distinct=0;
    for(int i=0;i<N;i++) {
        const char *word=regions[i%12]; size_t at=(size_t)hash(word)&(CAP-1);
        while(keys[at] && strcmp(keys[at],word)) at=(at+1)&(CAP-1);
        if(!keys[at]){keys[at]=word;distinct++;}
        counts[at]++; weighted+=(i%97)+1;
    }
    long checksum=0; for(int i=0;i<CAP;i++)if(keys[i])checksum+=counts[i]*(long)(strlen(keys[i])+1);
    printf("%d %d %lld %ld\n",N,distinct,weighted,checksum);
    return 0;
}
