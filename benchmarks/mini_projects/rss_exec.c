#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
int main(int argc,char **argv) {
    if(argc<2)return 125;
    pid_t pid=fork();if(pid<0){perror("fork");return 125;}
    if(pid==0){execvp(argv[1],argv+1);perror("execvp");_exit(errno==ENOENT?127:126);}
    int status=0;struct rusage usage;
    if(wait4(pid,&status,0,&usage)<0){perror("wait4");return 125;}
#ifdef __APPLE__
    long rss_kib=(long)(usage.ru_maxrss/1024);
#else
    long rss_kib=usage.ru_maxrss;
#endif
    fprintf(stderr,"PISKRA_RSS_KIB=%ld\n",rss_kib);
    if(WIFEXITED(status))return WEXITSTATUS(status);
    if(WIFSIGNALED(status))return 128+WTERMSIG(status);
    return 125;
}
