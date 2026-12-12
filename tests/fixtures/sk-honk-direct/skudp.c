// SPDX-License-Identifier: GPL-2.0-only
// Isolated guest only. Echo five datagrams over a known namespace topology.
#include <arpa/inet.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
// Closed loop fixture: only acknowledge a UDP association on loopback, and
// reflect five one-byte payloads with the expected documentation address.
// Does not open an outbound connection, relay traffic or implement CONNECT.
static int peer(int kind,int port) {
    int fd=socket(AF_INET,kind,0);
    struct sockaddr_in a={ .sin_family=AF_INET, .sin_port=htons(port),
                           .sin_addr.s_addr=htonl(INADDR_LOOPBACK) };
    if(fd<0 || bind(fd,(struct sockaddr *)&a,sizeof a)<0){perror("bind");exit(1);}
    return fd;
}
static int mockproxy(void) {
    alarm(18);
    int fd=peer(SOCK_STREAM,19888);
    int udp=peer(SOCK_DGRAM,19889);
    unsigned char b[290];
    unsigned char ok[10]={5,0,0,1,127,0,0,1,19889/256,19889%256};
    unsigned char goal[10]={0,0,0,1,192,0,2,80,5201/256,5201%256};
    if(listen(fd,1))return 2;
    int s=accept(fd,NULL,NULL);
    if(s<0 || recv(s,b,3,MSG_WAITALL)!=3 || b[0]!=5 || b[1]!=1 || b[2]!=0 ||
       send(s,ok,2,0)!=2 || recv(s,b,10,MSG_WAITALL)!=10 || b[0]!=5 || b[1]!=3 ||
       b[3]!=1 || send(s,ok,10,0)!=10)return 3;
    puts("SKHD_MOCK_ASSOCIATION");
    for(int i=0;i<5;i++){
        struct sockaddr_in addr={0};
        socklen_t len=sizeof addr;
        if(recvfrom(udp,b,sizeof b,0,(struct sockaddr*)&addr,&len)!=11 ||
           addr.sin_addr.s_addr!=htonl(INADDR_LOOPBACK) || memcmp(b,goal,10) ||
           b[10]!=i+1||sendto(udp,b,11,0,(struct sockaddr*)&addr,len)!=11)return 4;
    }
    puts("SKHD_MOCK_ECHOES=5");
    sleep(1);
    return 0;
}
static int sock(int port) {
    int fd=socket(AF_INET,SOCK_DGRAM,0);
    struct sockaddr_in a={ .sin_family=AF_INET, .sin_port=htons(port) };
    if(fd<0 || bind(fd,(struct sockaddr *)&a,sizeof a)<0){ perror("bind"); exit(1); }
    return fd;
}
int main(int argc,char **argv) {
    if(argc!=2)return 1;
    setbuf(stdout,NULL);
    if(!strcmp(argv[1],"mockproxy"))return mockproxy();
    if(!strcmp(argv[1],"server")){
        struct pollfd fds[2]={{sock(5201),POLLIN,0},{sock(5202),POLLIN,0}};
        while(poll(fds,2,30000)>0)for(int i=0;i<2;i++)if(fds[i].revents & POLLIN){
            struct sockaddr_in peer;
            socklen_t len=sizeof peer;
            char c;
            if(recvfrom(fds[i].fd,&c,1,0,(struct sockaddr*)&peer,&len)!=1)return 1;
            if(sendto(fds[i].fd,&c,1,0,(struct sockaddr*)&peer,len)!=1)return 1;
        }
        return 0;
    }
    int blocked=!strcmp(argv[1],"blocked");
    int port=blocked?20001:atoi(argv[1]),fd=sock(port),drop=blocked||port==20005;
    struct sockaddr_in dest={ .sin_family=AF_INET, .sin_port=htons(port==20006?5202:5201) };
    inet_pton(AF_INET,"192.0.2.80",&dest.sin_addr);
    if(connect(fd,(struct sockaddr*)&dest,sizeof dest))return 1;
    struct pollfd p={fd,POLLIN,0};
    for(char c=1;c<=5;c++) {
        if(send(fd,&c,1,0)!=1)return 1;
        int n=poll(&p,1,drop?100:4500);
        if(drop){ if(n!=0)return 1; continue; }
        char r;
        if(n<=0||recv(fd,&r,1,0)!=1||r!=c){perror("echo");return 1;}
    }
    return 0;
}
