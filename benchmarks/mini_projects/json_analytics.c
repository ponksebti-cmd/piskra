#include <stdio.h>
#include <stdlib.h>
#include "yyjson.h"
int main(int argc,char **argv) {
    if(argc!=2)return 2;
    FILE *f=fopen(argv[1],"rb");if(!f)return 3;
    if(fseek(f,0,SEEK_END)){fclose(f);return 4;}long n=ftell(f);if(n<0){fclose(f);return 5;}rewind(f);
    char *buf=malloc((size_t)n+1);if(!buf){fclose(f);return 6;}
    size_t got=fread(buf,1,(size_t)n,f);fclose(f);if(got!=(size_t)n){free(buf);return 7;}buf[n]=0;
    yyjson_doc *doc=yyjson_read(buf,(size_t)n,0);free(buf);if(!doc)return 8;
    yyjson_val *root=yyjson_doc_get_root(doc);long long amount=0;long active=0;
    yyjson_arr_iter it=yyjson_arr_iter_with(root);yyjson_val *row;
    while((row=yyjson_arr_iter_next(&it))){yyjson_val *v=yyjson_obj_get(row,"amount"),*a=yyjson_obj_get(row,"active");amount+=(long long)yyjson_get_sint(v);if(yyjson_get_bool(a))active++;}
    printf("%zu %lld %ld\n",yyjson_arr_size(root),amount,active);yyjson_doc_free(doc);return 0;
}
