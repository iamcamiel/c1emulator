/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Camiel Vanderhoeven
 *
 * Native launcher for the shared emulator core used by WebAssembly. Disk images are
 * opened read/write by default; --overlay instead opens them read-only and
 * selects private sparse guest writes. ROMs always use read-only streams.
 * Nothing in this layer synthesizes a guest serial reply.
 */
/* Module purpose: Native launcher and terminal/media host.
 * Structure: open_disks() selects persistent or overlay media policy;
 * open_terminal() and read_input() connect console I/O. main() optionally
 * selects an Ethernet interface with c1_eth_open(), then invokes c1_start()/
 * c1_step() and flush_serial() to execute the shared core and emit output.
 */
#define _POSIX_C_SOURCE 200809L
#define C1_HOST_IMPLEMENTATION
#include "browser_host.h"
#include "native-ethernet.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <signal.h>
#include <limits.h>
#include <errno.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#else
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#endif

/* This is deliberately the reactor ABI exported to JavaScript, not a
 * second CPU implementation. Host pacing is outside the core on both paths. */
extern int c1_start(int argc,char **argv);
extern int c1_step(unsigned steps);
extern int c1_put_byte(int value);
extern double c1_cycles(void);
extern int c1_front_rom(void);
extern unsigned c1_mode(void);

enum { PATH_CAP=4096, INPUT_CAP=16384, SERIAL_CAP=16384, TAIL_CAP=8192 };
static const char *disk_names[]={"spu.img","da0.img","da1.img"};
static const int32_t disk_geometry[]={17694720,436203520,436203520};
static struct {FILE *file;int32_t size;} disks[3];
static FILE *status;
static unsigned char serial[SERIAL_CAP];
static size_t serial_used;
static char tail[TAIL_CAP+1];
static size_t tail_used;
static unsigned char input[INPUT_CAP];
static unsigned in_head,in_count;
static volatile sig_atomic_t stopped;
static bool input_eof;
static bool use_overlay;
#ifdef _WIN32
static HANDLE console_in,console_out;
static DWORD input_mode,output_mode;
static bool input_saved,output_saved,application_cursor;
#else
static struct termios original_term;
static bool term_saved;
static int input_flags=-1;
#endif

static void flush_serial(void) {
    if(serial_used) { fwrite(serial,1,serial_used,stdout); fflush(stdout); serial_used=0; }
}
void c1_host_tx(int value) {
    const unsigned char c=(unsigned char)value;
    if(serial_used==sizeof serial)flush_serial();
    serial[serial_used++]=c;
    /* Keep a sliding transcript suffix solely to identify real guest prompt
     * boundaries when Secure Execution auto-boots; it is not replay data. */
    if(tail_used==TAIL_CAP){memmove(tail,tail+1,TAIL_CAP-1);--tail_used;}
    tail[tail_used++]=(char)(c?c:1);tail[tail_used]='\0';
#ifdef _WIN32
    /* The Windows console receives explicit key events; track the guest
     * VT100 DECCKM mode to map cursor keys as xterm does. */
    if(tail_used>=5&&!memcmp(tail+tail_used-5,"\033[?1h",5))application_cursor=true;
    if(tail_used>=5&&!memcmp(tail+tail_used-5,"\033[?1l",5))application_cursor=false;
    if(tail_used>=2&&!memcmp(tail+tail_used-2,"\033c",2))application_cursor=false;
#endif
}
int32_t c1_host_media_size(int id) {
    return id>=0&&id<3&&disks[id].file?disks[id].size:-1;
}
int32_t c1_host_media_read(int id,uint32_t offset,void *buffer,uint32_t length) {
    const int32_t size=c1_host_media_size(id);
    if(size<0||offset>(uint32_t)size||length>(uint32_t)size-offset||length>INT32_MAX)return -1;
    if(fseek(disks[id].file,(long)offset,SEEK_SET)!=0)return -1;
    size_t n=fread(buffer,1,length,disks[id].file);
    return n==length?(int32_t)n:-1;
}
/* Only the three explicitly opened disk handles can receive persistent
 * writes. The browser never links this capability. Each successful write is
 * flushed before reporting completion; ROM files never enter this array. */
int c1_host_media_writable(int id) {
    return !use_overlay && c1_host_media_size(id)>0;
}
int32_t c1_host_media_write(int id,uint32_t offset,const void *buffer,uint32_t length) {
    const int32_t size=c1_host_media_size(id);
    if(!c1_host_media_writable(id) || offset>(uint32_t)size ||
       length>(uint32_t)size-offset || length>INT32_MAX)return -1;
    FILE *f=disks[id].file;
    if(fseek(f,(long)offset,SEEK_SET)!=0 || fwrite(buffer,1,length,f)!=length || fflush(f)!=0)
        return -1;
    return (int32_t)length;
}
static bool join_path(char *out,size_t cap,const char *dir,const char *name) {
    int n=snprintf(out,cap,"%s/%s",dir,name);
    return n>=0&&(size_t)n<cap;
}
static void clean_up(void) {
    flush_serial();
    c1_eth_close();
    for(unsigned i=0;i<3;i++)if(disks[i].file)fclose(disks[i].file);
#ifdef _WIN32
    if(input_saved)SetConsoleMode(console_in,input_mode);
    if(output_saved)SetConsoleMode(console_out,output_mode);
#else
    if(term_saved)tcsetattr(STDIN_FILENO,TCSAFLUSH,&original_term);
    if(input_flags>=0)fcntl(STDIN_FILENO,F_SETFL,input_flags);
#endif
}
static void stop_signal(int sig){(void)sig;stopped=1;}
static bool open_disks(const char *dir) {
    char path[PATH_CAP];
    for(unsigned i=0;i<3;i++) {
        if(!join_path(path,sizeof path,dir,disk_names[i]))return false;
        disks[i].file=fopen(path,use_overlay?"rb":"r+b");
        if(!disks[i].file||fseek(disks[i].file,0,SEEK_END)!=0){fprintf(status,"Cannot open %s media: %s (%s)%s\n",use_overlay?"read-only":"writable",path,strerror(errno),use_overlay?"":"; use --overlay for disposable writes");return false;}
        long length=ftell(disks[i].file);
        if(length!=disk_geometry[i]){fprintf(status,"Unexpected disk geometry: %s\n",path);return false;}
        disks[i].size=(int32_t)length;
    }
    return true;
}
static bool set_env(const char *key,const char *value) {
#ifdef _WIN32
    return _putenv_s(key,value?value:"")==0;
#else
    return (value?setenv(key,value,1):unsetenv(key))==0;
#endif
}
static void push_byte(unsigned char c) {
    /* Ctrl-] exits the host. Ctrl-C is intentionally passed through, so
     * native guest interrupt/abort handling remains the same as serial. */
    if(c==29){stopped=1;return;}
    if(in_count<INPUT_CAP){input[(in_head+in_count)%INPUT_CAP]=c;++in_count;}
}
static void push_string(const char *s){while(*s&&!stopped)push_byte((unsigned char)*s++);}
static bool open_terminal(void) {
#ifdef _WIN32
    console_in=GetStdHandle(STD_INPUT_HANDLE);console_out=GetStdHandle(STD_OUTPUT_HANDLE);
    if(GetConsoleMode(console_in,&input_mode)) {
        /* Disable host Ctrl-C processing; KEY_EVENT records below are raw
         * guest input. Keep resize/mouse events out of the byte stream. */
        if(!SetConsoleMode(console_in,input_mode&~(ENABLE_PROCESSED_INPUT|ENABLE_LINE_INPUT|ENABLE_ECHO_INPUT)))return false;
        input_saved=true;
    }
    if(GetConsoleMode(console_out,&output_mode)&&SetConsoleMode(console_out,output_mode|ENABLE_VIRTUAL_TERMINAL_PROCESSING))output_saved=true;

#else
    if(isatty(STDIN_FILENO)) {
        if(tcgetattr(STDIN_FILENO,&original_term)!=0)return false;
        struct termios raw=original_term;
        raw.c_iflag &= ~(BRKINT|ICRNL|INPCK|ISTRIP|IXON);
        raw.c_oflag &= ~OPOST;
        raw.c_cflag |= CS8;
        raw.c_lflag &= ~(ECHO|ICANON|IEXTEN|ISIG);
        raw.c_cc[VMIN]=0;raw.c_cc[VTIME]=0;
        if(tcsetattr(STDIN_FILENO,TCSAFLUSH,&raw)!=0)return false;
        term_saved=true;
    }
    input_flags=fcntl(STDIN_FILENO,F_GETFL);
    if(input_flags<0||fcntl(STDIN_FILENO,F_SETFL,input_flags|O_NONBLOCK)<0)return false;
#endif
    return true;
}
static void read_input(void) {
    if(input_eof||in_count>=INPUT_CAP)return;
#ifdef _WIN32
    if(input_saved) {
        DWORD available=0,n=0;INPUT_RECORD event;
        while(in_count+8<INPUT_CAP&&GetNumberOfConsoleInputEvents(console_in,&available)&&available) {
            if(!ReadConsoleInputW(console_in,&event,1,&n)||n!=1){input_eof=true;break;}
            if(event.EventType!=KEY_EVENT||!event.Event.KeyEvent.bKeyDown)continue;
            const KEY_EVENT_RECORD *k=&event.Event.KeyEvent;
            if(k->uChar.UnicodeChar&&k->uChar.UnicodeChar<128){
                for(unsigned i=0;i<k->wRepeatCount;i++)push_byte((unsigned char)k->uChar.UnicodeChar);
                continue;
            }
            /* VT100 cursor/application sequences, not Windows extended
             * keycode bytes. Terminal protocol is visible by both hosts. */
            switch(k->wVirtualKeyCode) {
                case VK_UP:push_string(application_cursor?"\033OA":"\033[A");break;
                case VK_DOWN:push_string(application_cursor?"\033OB":"\033[B");break;
                case VK_RIGHT:push_string(application_cursor?"\033OC":"\033[C");break;
                case VK_LEFT:push_string(application_cursor?"\033OD":"\033[D");break;
                case VK_HOME:push_string(application_cursor?"\033OH":"\033[H");break;
                case VK_END:push_string(application_cursor?"\033OF":"\033[F");break;
                case VK_INSERT:push_string("\033[2~");break;
                case VK_DELETE:push_string("\033[3~");break;
                case VK_PRIOR:push_string("\033[5~");break;
                case VK_NEXT:push_string("\033[6~");break;
                case VK_F1:push_string("\033OP");break;
                case VK_F2:push_string("\033OQ");break;
                case VK_F3:push_string("\033OR");break;
                case VK_F4:push_string("\033OS");break;
            }
        }
    } else {
        unsigned char bytes[256];DWORD avail=sizeof bytes,n=0;
        if(GetFileType(console_in)==FILE_TYPE_PIPE){
            if(!PeekNamedPipe(console_in,NULL,0,NULL,&avail,NULL)){input_eof=true;return;}
        }
        if(avail>sizeof bytes)avail=sizeof bytes;
        if(avail>INPUT_CAP-in_count)avail=INPUT_CAP-in_count;
        if(avail&&ReadFile(console_in,bytes,avail,&n,NULL)){
            if(!n)input_eof=true;
            for(DWORD j=0;j<n;j++)push_byte(bytes[j]);
        }else if(avail)input_eof=true;
    }
#else
    unsigned char bytes[256];size_t want=INPUT_CAP-in_count;
    if(want>sizeof bytes)want=sizeof bytes;
    ssize_t n=read(STDIN_FILENO,bytes,want);
    if(n>0)for(ssize_t i=0;i<n;i++)push_byte(bytes[i]);
    else if(n==0&&!isatty(STDIN_FILENO))input_eof=true;
    else if(n<0&&errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR)input_eof=true;
#endif
}
static uint64_t monotonic_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER ticks,freq;
    if(!QueryPerformanceCounter(&ticks)||!QueryPerformanceFrequency(&freq))return 0;
    return (uint64_t)(ticks.QuadPart/freq.QuadPart)*1000000000u+
           (uint64_t)(ticks.QuadPart%freq.QuadPart)*1000000000u/(uint64_t)freq.QuadPart;
#else
    struct timespec t;if(clock_gettime(CLOCK_MONOTONIC,&t)!=0)return 0;
    return (uint64_t)t.tv_sec*1000000000u+(uint64_t)t.tv_nsec;
#endif
}
static void wait_ns(uint64_t n) {
#ifdef _WIN32
    Sleep((DWORD)((n+999999u)/1000000u));
#else
    struct timespec t={(time_t)(n/1000000000u),(long)(n%1000000000u)};
    while(nanosleep(&t,&t)<0&&errno==EINTR&&!stopped){}
#endif
}
static bool ends(const char *suffix) {
    const size_t n=strlen(suffix);
    return tail_used>=n&&!memcmp(tail+tail_used-n,suffix,n);
}
static void send_prompt(const char *s) { push_string(s);tail_used=0;tail[0]='\0'; }
static void milestone(const char *name){fprintf(status,"\n[C1: reached %s at %.0f cycles]\n",name,c1_cycles());}
static void usage(const char *prog) {
    fprintf(stderr,"Usage: %s --media DIRECTORY [--profile local|secure] [--overlay] [--trace] [--fast]\n"
      "       %s --list-interfaces\n"
      "       Ethernet: --ethernet EXACT_INTERFACE [--ethernet-mac 02:xx:xx:xx:xx:xx]\n"
      "       %s --demo BOOT-BLOCK [--trace]\n"
      "Testing: --until fp|spu|login, --verify-login, --max-cycles N, --diagnostic-direct or --diagnostic-hle.\n"
      "Disk images are writable by default; --overlay makes disk changes temporary. ROMs remain read-only.\n"
      "Ctrl-] stops the host; Ctrl-C is passed to the guest. Full native boot is paced.\n",prog,prog,prog);
}
int main(int argc,char **argv) {
    const char *media=NULL,*demo=NULL,*until=NULL,*ethernet=NULL,*ethernet_mac=NULL;
    bool list_interfaces=false;
    bool secure=false,fast=false,trace=false,direct=false,hle=false,verify_login=false;
    double max_cycles=0;
    for(int i=1;i<argc;i++){
        if(!strcmp(argv[i],"--media")&&i+1<argc)media=argv[++i];
        else if(!strcmp(argv[i],"--demo")&&i+1<argc)demo=argv[++i];
        else if(!strcmp(argv[i],"--list-interfaces"))list_interfaces=true;
        else if(!strcmp(argv[i],"--ethernet")&&i+1<argc)ethernet=argv[++i];
        else if(!strcmp(argv[i],"--ethernet-mac")&&i+1<argc)ethernet_mac=argv[++i];
        else if(!strcmp(argv[i],"--profile")&&i+1<argc){const char *v=argv[++i];if(!strcmp(v,"secure"))secure=true;else if(strcmp(v,"local")){usage(argv[0]);return 2;}}
        else if(!strcmp(argv[i],"--until")&&i+1<argc){until=argv[++i];if(strcmp(until,"fp")&&strcmp(until,"spu")&&strcmp(until,"login")){usage(argv[0]);return 2;}}
        else if(!strcmp(argv[i],"--max-cycles")&&i+1<argc){char *end;max_cycles=strtod(argv[++i],&end);if(*end||!(max_cycles>0)){usage(argv[0]);return 2;}}
        else if(!strcmp(argv[i],"--verify-login"))verify_login=true;
        else if(!strcmp(argv[i],"--fast"))fast=true;
        else if(!strcmp(argv[i],"--overlay"))use_overlay=true;
        else if(!strcmp(argv[i],"--trace"))trace=true;
        else if(!strcmp(argv[i],"--diagnostic-direct"))direct=true;
        else if(!strcmp(argv[i],"--diagnostic-hle"))direct=hle=true;
        else{usage(argv[0]);return 2;}
    }
    if(list_interfaces){
        if(argc!=2){usage(argv[0]);return 2;}
        return c1_eth_list(stdout,stderr)==0?0:2;
    }
    if((ethernet_mac&&!ethernet)||(ethernet&&demo)){usage(argv[0]);return 2;}
    if((!media&&!demo)||(media&&demo)||(demo&&(until||verify_login))||(verify_login&&until)||(direct&&until&&!strcmp(until,"fp"))){usage(argv[0]);return 2;}
    if(until&&!strcmp(until,"login"))secure=true;
    if(verify_login){secure=true;if(!max_cycles)max_cycles=8000000000.0;}
    if(demo){fast=true;if(!max_cycles)max_cycles=10000000;}
    /* Preserve an independent diagnostic/status stream. On a normal native
     * console, verbose emulator trace must not interleave with guest bytes. */
#ifdef _WIN32
    int logfd=_dup(_fileno(stderr));status=logfd>=0?_fdopen(logfd,"w"):NULL;
#else
    int logfd=dup(STDERR_FILENO);status=logfd>=0?fdopen(logfd,"w"):NULL;
#endif
    if(!status){fputs("Cannot preserve status stream\n",stderr);return 2;}setvbuf(status,NULL,_IONBF,0);
    if(!trace){
#ifdef _WIN32
        if(!freopen("NUL","w",stderr))return 2;
#else
        if(!freopen("/dev/null","w",stderr))return 2;
#endif
    }
    atexit(clean_up);signal(SIGINT,stop_signal);signal(SIGTERM,stop_signal);
#ifdef _WIN32
    /* Every guest serial byte is already encoded; Windows text translation
     * would add an extra CR to CRLF output even in a redirected demo. */
    if(_setmode(_fileno(stdout),_O_BINARY)<0)return 2;
#endif
    if(!demo&&!open_terminal()){fputs("Cannot configure terminal\n",status);return 2;}
    int rc;
    char boot[PATH_CAP],cop[PATH_CAP],spurom[PATH_CAP],even[PATH_CAP],odd[PATH_CAP];
    if(demo){
        /* This explicit test runs the project's generated original serial
         * demonstration program. It is not a replacement for guest boot. */
        if(!set_env("C1_SPU_COLD_ROM",NULL)||!set_env("SPU_IOP_ROM_EVEN",NULL)||!set_env("SPU_IOP_ROM_ODD",NULL)||!set_env("C1_DA0",NULL)||!set_env("C1_DA1",NULL)||!set_env("SPU_SCAN_PROFILE",NULL)||!set_env("SPU_CONSOLE_INPUT",NULL))return 2;
        char *a[]={"spu","--boot-block",(char*)demo,NULL};rc=c1_start(3,a);
    }else{
        if(!open_disks(media)||!join_path(boot,sizeof boot,media,"boot.bin")||!join_path(cop,sizeof cop,media,"cop.bin")||
           !join_path(spurom,sizeof spurom,media,"spu-rom.bin")||!join_path(even,sizeof even,media,"iop-firmware/iop-even.bin")||!join_path(odd,sizeof odd,media,"iop-firmware/iop-odd.bin"))return 2;
        if(!set_env("SPU_SCAN_PROFILE","archive")||!set_env("SPU_SASI_OVERLAY","1")||!set_env("C1_GUEST_TIMER","1")||
           !set_env("C1_DA0","@da0")||!set_env("C1_DA1","@da1")||!set_env("SPU_CONSOLE_INPUT",NULL)||
           !set_env("C1_SPU_COLD_ROM",direct?NULL:spurom)||!set_env("SPU_IOP_ROM_EVEN",hle?NULL:even)||!set_env("SPU_IOP_ROM_ODD",hle?NULL:odd))return 2;
        /* Only the explicitly selected native interface is opened. Do this
         * after disk validation and before core reset, which reads its MAC. */
        if(ethernet&&c1_eth_open(ethernet,ethernet_mac,status)!=0)return 2;
        char *a[]={"spu","--boot-block",boot,cop,"@spu",NULL};rc=c1_start(5,a);
    }
    if(rc){fprintf(status,"C1 initialization failed (%d); use --trace for details.\n",rc);return rc;}
    fprintf(status,"[C1 native: %s; %s; Ctrl-] exits host]\n",fast?"unpaced explicit test":"wall-time paced",demo?"no disks":use_overlay?"private disk overlay":"persistent disk writes");
    unsigned stage=direct?1:0;bool demo_echo=false,reached_fp=false,reached_spu=false;
    while(!stopped){
        if(!demo)read_input();
        while(in_count&&c1_put_byte(input[in_head])){in_head=(in_head+1)%INPUT_CAP;--in_count;}
        const uint64_t start=monotonic_ns();const double before=c1_cycles();
        const bool front=c1_front_rom()!=0;
        rc=c1_step(24);flush_serial();
        if(rc){fprintf(status,"\nC1 stopped (%d) at %.0f cycles\n",rc,c1_cycles());return rc==1?0:rc;}
        if(demo){
            if(!demo_echo&&strstr(tail,"SPU SERIAL DEMO")){demo_echo=true;send_prompt("Z");}
            else if(demo_echo&&ends("Z")){milestone("native serial echo");return 0;}
        }else{
            if(!reached_fp&&ends("(fp)> ")){
                reached_fp=true;if(until)milestone("front-panel prompt");
                if(until&&!strcmp(until,"fp"))return 0;
                if(secure||(until&&!strcmp(until,"spu"))){stage=1;send_prompt("boot\r");}
            }else if(stage==1&&strstr(tail,"SPU UNIX boot sp1")&&ends(": ")&&(secure||(until&&!strcmp(until,"spu")))){
                stage=2;send_prompt("dk(1,0)unix\r");
            }else if(!reached_spu&&ends("(spu)> ")){
                reached_spu=true;if(until)milestone("SPU prompt");
                if(until&&!strcmp(until,"spu"))return 0;
                if(secure){stage=3;send_prompt("/mnt/os/boot\r");}
            }else if(stage==3&&ends("login: ")){
                if(until||verify_login)milestone("UNIX login prompt");stage=4;
                if(until&&!strcmp(until,"login"))return 0;
                /* Explicit verification mode uses only the published demo
                 * account. Normal interactive boot never enters credentials. */
                if(verify_login)send_prompt("user\r");
            }else if(verify_login&&stage==4&&(ends("Password:")||ends("Password: "))){
                stage=5;send_prompt("user\r");
            }else if(verify_login&&stage==5&&ends("c1% ")){
                milestone("UNIX shell");stage=6;send_prompt("echo C1_NATIVE_PARITY\r");
            }else if(verify_login&&stage==6&&strstr(tail,"\nC1_NATIVE_PARITY\r\n")){
                /* Require the actual output line, not merely command echo. */
                milestone("UNIX command output");return 0;
            }
        }
        if(max_cycles&&c1_cycles()>=max_cycles){fprintf(status,"\nCycle budget reached at %.0f cycles\n",c1_cycles());return 4;}
        if(!fast){
            /* Match browser runner rates (5.4 MHz in front ROM, 8 MHz in
             * normal SPU mode). Each slice has its own wall-time anchor;
             * sleeping/host stalls never generate catch-up debt. */
            const double rate=front?5400.0:8000.0;
            const uint64_t budget=(uint64_t)((c1_cycles()-before)*1000000.0/rate);
            const uint64_t now=monotonic_ns(),spent=now>=start?now-start:budget;
            if(spent<budget)wait_ns(budget-spent);
        }
    }
    return 0;
}
