/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Connect the emulated EXOS Ethernet board to one explicitly
 * selected native host interface using an optional pcap/Npcap runtime.
 * Structure: load_pcap() resolves the small capture/injection ABI at runtime;
 * c1_eth_list() and c1_eth_open() enumerate/select, c1_host_eth_rx()/tx()
 * enforce the guest MAC and frame boundary, and c1_eth_close() shuts down.
 * The browser has no equivalent capability. */
#define _POSIX_C_SOURCE 200809L
#include "native-ethernet.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <errno.h>
#ifdef _WIN32
/* The pcap ABI uses the platform's struct timeval. Keep Winsock before
 * windows.h to avoid an incompatible old Winsock declaration. */
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#else
#include <dlfcn.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netpacket/packet.h>
#endif

/* Only these stable public pcap ABI declarations are needed. See upstream
 * libpcap pcap/pcap.h and pcap/bpf.h (the-tcpdump-group/libpcap), and the
 * Npcap API reference https://npcap.com/guide/wpcap/ for the equivalent
 * Windows ABI. No private pcap layout or SDK/library is bundled.
 * struct timeval is taken from each host's system header: Windows uses two
 * 32-bit longs, whereas 64-bit Linux uses its native time representation.
 * pcap_pkthdr's captured/original lengths are two 32-bit unsigned fields. */
typedef struct pcap pcap_t;
typedef struct pcap_addr {
    struct pcap_addr *next;
    struct sockaddr *addr,*netmask,*broadaddr,*dstaddr;
} pcap_addr_t;
typedef struct pcap_if {
    struct pcap_if *next;
    char *name,*description;
    pcap_addr_t *addresses;
    unsigned int flags;
} pcap_if_t;
struct pcap_pkthdr { struct timeval ts; uint32_t caplen,len; };
struct bpf_insn;
struct bpf_program { unsigned int bf_len; struct bpf_insn *bf_insns; };

enum { PCAP_ERRBUF_SIZE=256, DLT_EN10MB=1, ETH_HEADER=14, ETH_MIN_FRAME=60,
       ETH_MAX_FRAME=1518, RX_BUDGET=32 };
static struct {
    int (*findalldevs)(pcap_if_t **,char *);
    void (*freealldevs)(pcap_if_t *);
    pcap_t *(*open_live)(const char *,int,int,int,char *);
    int (*datalink)(pcap_t *);
    int (*setnonblock)(pcap_t *,int,char *);
    int (*compile)(pcap_t *,struct bpf_program *,const char *,int,uint32_t);
    int (*setfilter)(pcap_t *,struct bpf_program *);
    void (*freecode)(struct bpf_program *);
    int (*next_ex)(pcap_t *,struct pcap_pkthdr **,const unsigned char **);
    int (*sendpacket)(pcap_t *,const unsigned char *,int);
    char *(*geterr)(pcap_t *);
    void (*close)(pcap_t *);
} api;
#ifdef _WIN32
static HMODULE pcap_library;
#else
static void *pcap_library;
#endif
static pcap_t *capture;
static uint8_t guest_mac[6];
static FILE *status_stream;
static bool active, reported_error;
#ifdef C1_ETHERNET_TEST
static const struct c1_eth_test_ops *test_ops;
#endif

/* Npcap installs its DLLs below the Windows system directory. Load the
 * explicit system path (not a DLL in the working directory or PATH). On
 * Linux only the platform library names are requested from the dynamic
 * linker. See https://npcap.com/guide/npcap-devguide.html for the Windows
 * Npcap subdirectory and API-compatible installation. pcap is never loaded
 * for ordinary non-networked emulator runs. */
static int load_pcap(FILE *errors) {
    if(pcap_library)return 0;
#ifdef _WIN32
    wchar_t path[MAX_PATH];
    unsigned n=GetSystemDirectoryW(path,MAX_PATH);
    if(n && n+sizeof(L"\\Npcap\\wpcap.dll")/sizeof(wchar_t)<MAX_PATH){
        memcpy(path+n,L"\\Npcap\\wpcap.dll",sizeof(L"\\Npcap\\wpcap.dll"));
        pcap_library=LoadLibraryExW(path,NULL,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(!pcap_library){
            /* Npcap may be installed in WinPcap API-compatible mode. */
            memcpy(path+n,L"\\wpcap.dll",sizeof(L"\\wpcap.dll"));
            pcap_library=LoadLibraryExW(path,NULL,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
    }
#else
    const char *libraries[]={"libpcap.so.1","libpcap.so.0.8","libpcap.so",NULL};
    for(unsigned i=0;libraries[i]&&!pcap_library;++i)pcap_library=dlopen(libraries[i],RTLD_NOW|RTLD_LOCAL);
#endif
    if(!pcap_library){fprintf(errors,"Ethernet unavailable: install Npcap (Windows) or libpcap runtime (Linux).\n");return -1;}
#ifdef _WIN32
#define LOAD(member) do { FARPROC sym=GetProcAddress(pcap_library,"pcap_" #member); \
    if(!sym)goto missing; memcpy(&api.member,&sym,sizeof api.member); } while(0)
#else
#define LOAD(member) do { void *sym=dlsym(pcap_library,"pcap_" #member); \
    if(!sym)goto missing; memcpy(&api.member,&sym,sizeof api.member); } while(0)
#endif
    LOAD(findalldevs); LOAD(freealldevs); LOAD(open_live); LOAD(datalink);
    LOAD(setnonblock); LOAD(compile); LOAD(setfilter); LOAD(freecode);
    LOAD(next_ex); LOAD(sendpacket); LOAD(geterr); LOAD(close);
#undef LOAD
    return 0;
missing:
    fprintf(errors,"Ethernet unavailable: pcap runtime is missing a required API.\n");
#ifdef _WIN32
    FreeLibrary(pcap_library);
#else
    dlclose(pcap_library);
#endif
    pcap_library=NULL;memset(&api,0,sizeof api);return -1;
}

static void free_pcap(void) {
    if(!pcap_library)return;
#ifdef _WIN32
    FreeLibrary(pcap_library);
#else
    dlclose(pcap_library);
#endif
    pcap_library=NULL;memset(&api,0,sizeof api);
}

int c1_eth_list(FILE *out,FILE *errors) {
    char err[PCAP_ERRBUF_SIZE]={0};pcap_if_t *devices=NULL;
    if(load_pcap(errors))return -1;
    if(api.findalldevs(&devices,err)!=0){fprintf(errors,"Cannot enumerate Ethernet interfaces: %s\n",err);free_pcap();return -1;}
    for(pcap_if_t *d=devices;d;d=d->next)
        if(d->name)fprintf(out,"%s%s%s\n",d->name,d->description?"\t":"",d->description?d->description:"");
    if(!devices)fprintf(out,"No pcap interfaces available.\n");
    api.freealldevs(devices);free_pcap();return 0;
}

static int hex_digit(char c) {
    if(c>='0'&&c<='9')return c-'0';
    if(c>='a'&&c<='f')return c-'a'+10;
    if(c>='A'&&c<='F')return c-'A'+10;
    return -1;
}
static bool parse_mac(const char *s,uint8_t mac[6]) {
    if(!s||strlen(s)!=17)return false;
    for(unsigned i=0;i<6;++i){
        int a=hex_digit(s[i*3]),b=hex_digit(s[i*3+1]);
        if(a<0||b<0||(i<5&&s[i*3+2]!=':'))return false;
        mac[i]=(uint8_t)(a*16+b);
    }
    /* The guest must not claim a globally assigned vendor MAC or multicast
     * address. A locally administered unicast avoids colliding with an
     * ordinary host adapter's factory address. */
    return (mac[0]&3u)==2u;
}
static bool random_mac(uint8_t mac[6]) {
#ifdef _WIN32
    HMODULE bcrypt=LoadLibraryExW(L"bcrypt.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!bcrypt)return false;
    typedef LONG (WINAPI *random_fn)(void *,unsigned char *,unsigned long,unsigned long);
    FARPROC sym=GetProcAddress(bcrypt,"BCryptGenRandom");random_fn random_bytes=NULL;
    memcpy(&random_bytes,&sym,sizeof random_bytes);
    bool ok=random_bytes&&random_bytes(NULL,mac,6,2)==0; /* system-preferred RNG */
    FreeLibrary(bcrypt);if(!ok)return false;
#else
    FILE *f=fopen("/dev/urandom","rb");if(!f)return false;
    bool ok=fread(mac,1,6,f)==6;fclose(f);if(!ok)return false;
#endif
    mac[0]=(uint8_t)((mac[0]&0xfcu)|2u);return true;
}
/* Check the address against the host's currently enumerated link addresses.
 * Windows pcap enumeration has no AF_PACKET addresses, so use the system
 * IP Helper API dynamically to check local adapters without a new library
 * dependency. This cannot know every other station on the LAN; users who
 * supply a stable MAC must still assign it uniquely on their network. */
static bool host_mac_conflict(const pcap_if_t *devices,const uint8_t mac[6]) {
#ifdef _WIN32
    (void)devices;
    HMODULE helper=LoadLibraryExW(L"iphlpapi.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!helper)return false;
    typedef ULONG (WINAPI *get_adapters_fn)(ULONG,ULONG,PVOID,PIP_ADAPTER_ADDRESSES,PULONG);
    FARPROC sym=GetProcAddress(helper,"GetAdaptersAddresses");get_adapters_fn get_adapters=NULL;
    memcpy(&get_adapters,&sym,sizeof get_adapters);
    bool clash=false;ULONG bytes=0;
    if(get_adapters&&get_adapters(AF_UNSPEC,0,NULL,NULL,&bytes)==ERROR_BUFFER_OVERFLOW){
        /* An interface can be added between calls, so allow one resize. */
        for(unsigned tries=0;tries<2&&bytes<=1024u*1024u;++tries){
            PIP_ADAPTER_ADDRESSES adapters=malloc(bytes);if(!adapters)break;
            ULONG r=get_adapters(AF_UNSPEC,0,NULL,adapters,&bytes);
            if(r==NO_ERROR){
                for(PIP_ADAPTER_ADDRESSES a=adapters;a;a=a->Next)
                    if(a->PhysicalAddressLength==6&&!memcmp(a->PhysicalAddress,mac,6)){clash=true;break;}
            }
            free(adapters);if(r!=ERROR_BUFFER_OVERFLOW)break;
        }
    }
    FreeLibrary(helper);return clash;
#else
    for(const pcap_if_t *d=devices;d;d=d->next)
        for(const pcap_addr_t *a=d->addresses;a;a=a->next)
            if(a->addr&&a->addr->sa_family==AF_PACKET){
                const struct sockaddr_ll *link=(const struct sockaddr_ll *)a->addr;
                if(link->sll_halen==6&&!memcmp(link->sll_addr,mac,6))return true;
            }
    return false;
#endif
}
static void format_mac(char text[18],const uint8_t mac[6]) {
    snprintf(text,18,"%02x:%02x:%02x:%02x:%02x:%02x",mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
}
int c1_eth_open(const char *interface_name,const char *requested_mac,FILE *status) {
    char err[PCAP_ERRBUF_SIZE]={0},mac_text[18],filter[128];pcap_if_t *devices=NULL;
    struct bpf_program program={0};
    if(active||capture||!interface_name||!*interface_name)return -1;
    if(requested_mac?!parse_mac(requested_mac,guest_mac):!random_mac(guest_mac)){
        fprintf(status,"Ethernet: specify a locally administered unicast MAC (for example 02:xx:xx:xx:xx:xx).\n");return -1;
    }
    if(load_pcap(status))return -1;
    /* pcap_findalldevs/open_live/setnonblock and pcap_next_ex follow the
     * portable libpcap API. Match only an exact enumerated interface name;
     * do not fall back
     * to the 'any' pseudo-device, another NIC, or description matching. */
    if(api.findalldevs(&devices,err)!=0){fprintf(status,"Ethernet enumeration failed: %s\n",err);goto fail;}
    bool found=false;for(pcap_if_t *d=devices;d;d=d->next)if(d->name&&!strcmp(d->name,interface_name)){found=true;break;}
    if(!found||!strcmp(interface_name,"any")){fprintf(status,"Ethernet: exact interface not found; use --list-interfaces.\n");goto fail;}
    for(unsigned tries=0;host_mac_conflict(devices,guest_mac);++tries){
        if(requested_mac||tries==7||!random_mac(guest_mac)){
            fprintf(status,"Ethernet: guest MAC conflicts with a host adapter address.\n");goto fail;
        }
    }
    api.freealldevs(devices);devices=NULL;
    /* Promiscuous capture is necessary for frames sent to the guest's MAC,
     * different from the host NIC. A nonblocking handle plus kernel BPF
     * bounds capture work and does not expose unrelated unicast traffic. */
    capture=api.open_live(interface_name,65535,1,1,err);
    if(!capture){fprintf(status,"Ethernet open failed: %s\n",err);goto fail;}
    if(api.datalink(capture)!=DLT_EN10MB){fprintf(status,"Ethernet: selected adapter does not provide Ethernet frames.\n");goto fail;}
    if(api.setnonblock(capture,1,err)!=0){fprintf(status,"Ethernet nonblocking mode failed: %s\n",err);goto fail;}
    format_mac(mac_text,guest_mac);
    snprintf(filter,sizeof filter,"(ether dst %s or ether multicast) and not ether src %s",mac_text,mac_text);
    if(api.compile(capture,&program,filter,1,0xffffffffu)!=0){fprintf(status,"Ethernet filter compile failed: %s\n",api.geterr(capture));goto fail;}
    int filter_result=api.setfilter(capture,&program);api.freecode(&program);
    if(filter_result!=0){fprintf(status,"Ethernet filter install failed: %s\n",api.geterr(capture));goto fail;}
    status_stream=status;reported_error=false;active=true;
    fprintf(status,"[C1 Ethernet: %s; guest MAC %s]\n",interface_name,mac_text);return 0;
fail:
    if(devices)api.freealldevs(devices);
    if(capture){api.close(capture);capture=NULL;}
    free_pcap();memset(guest_mac,0,sizeof guest_mac);return -1;
}
void c1_eth_close(void) {
    active=false;if(capture){api.close(capture);capture=NULL;}free_pcap();
    memset(guest_mac,0,sizeof guest_mac);status_stream=NULL;reported_error=false;
#ifdef C1_ETHERNET_TEST
    test_ops=NULL;
#endif
}
int c1_host_eth_enabled(void){return active?1:0;}
void c1_host_eth_mac(uint8_t mac[6]){memcpy(mac,guest_mac,6);}

static int transport_error(const char *message) {
    if(status_stream&&!reported_error){fprintf(status_stream,"Ethernet I/O failed: %s\n",message);reported_error=true;}
    return -1;
}
static int next_frame(uint8_t *frame,size_t capacity) {
#ifdef C1_ETHERNET_TEST
    if(test_ops)return test_ops->rx(frame,capacity);
#endif
    struct pcap_pkthdr *header=NULL;const unsigned char *data=NULL;
    int r=api.next_ex(capture,&header,&data);
    if(r==0)return 0;
    if(r!=1)return transport_error(api.geterr(capture));
    /* Truncated, oversized or non-Ethernet frames cannot be delivered. A
     * distinct negative internal result lets RX skip the frame, not treat
     * it as a dead adapter or a transient empty queue. */
    if(!header||!data||header->caplen!=header->len||header->caplen>capacity||header->caplen>ETH_MAX_FRAME)return -2;
    memcpy(frame,data,header->caplen);return (int)header->caplen;
}
int c1_host_eth_rx(uint8_t *frame,size_t capacity) {
    if(!active)return 0;
    if(!frame||capacity<ETH_HEADER)return -1;
    /* BPF is the fast-path filter, but validate again at the guest boundary.
     * Limit dropped frames consumed per call so background traffic cannot
     * indefinitely stall the emulated clock. */
    for(unsigned i=0;i<RX_BUDGET;++i){
        int n=next_frame(frame,capacity);
        if(n==0||n==-1)return n;
        if(n<ETH_HEADER||(size_t)n>capacity||n>ETH_MAX_FRAME)continue;
        if(memcmp(frame+6,guest_mac,6)==0)continue; /* guest TX echo */
        if(memcmp(frame,guest_mac,6)!=0&&!(frame[0]&1u))continue;
        return n;
    }
    return 0;
}
int c1_host_eth_tx(const uint8_t *frame,size_t length) {
    if(!active||!frame||length<ETH_HEADER||length>ETH_MAX_FRAME)return -1;
    /* A guest cannot use this host interface to spoof another station's
     * source MAC. Pad short Ethernet frames with zeroes, never guest memory
     * beyond the indicated frame length. The NIC supplies the physical FCS. */
    if(memcmp(frame+6,guest_mac,6)!=0)return -1;
    uint8_t padded[ETH_MIN_FRAME]={0};
    if(length<ETH_MIN_FRAME){memcpy(padded,frame,length);frame=padded;length=ETH_MIN_FRAME;}
#ifdef C1_ETHERNET_TEST
    if(test_ops)return test_ops->tx(frame,length);
#endif
    if(api.sendpacket(capture,frame,(int)length)!=0)return transport_error(api.geterr(capture));
    return 0;
}
#ifdef C1_ETHERNET_TEST
int c1_eth_test_attach(const char *mac,const struct c1_eth_test_ops *ops) {
    if(active||capture||!ops||!ops->rx||!ops->tx||!parse_mac(mac,guest_mac))return -1;
    test_ops=ops;active=true;return 0;
}
#endif
