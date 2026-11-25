// Developer handset package transfer, signed Radio activation and diagnostics.
// Exit code 4: the phone refused (services/usb-diagnostics/README.md "USB access");
// standard error then says what to do on the phone.
#include <libusb.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <string.h>

static uint32_t word(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static uint32_t crc(const unsigned char *p,size_t n) {
    uint32_t v=~0u;
    while(n--){ v^=*p++; for(unsigned b=0;b<8;b++)v=(v>>1)^((0u-(v&1u))&0xedb88320u); }
    return ~v;
}
// Whether the phone stalled a request or the Open Runtime said "not allowed" (result 2), and
// to which request.
static int refused, refused_op;
static int control(libusb_device_handle *h, uint8_t dir, uint8_t op, uint16_t value, uint16_t index,
                   unsigned char *data, uint16_t length, unsigned timeout) {
    int rc=libusb_control_transfer(h,dir,op,value,index,data,length,timeout);
    if (rc==LIBUSB_ERROR_PIPE) { refused=1; refused_op=op; }
    return rc;
}
// What a refusal means: Display's word of what the cable may do now (its status page, word
// 451; runtime/protocol.rs USB_WORD), or NULL when it is something else, or an older image.
// tools/usb_access.py has the same sentences (tools/test_usb_access.py compares them).
static const char *why_refused(libusb_device_handle *h, int key, int glass) {
    unsigned char page[64];
    if (libusb_control_transfer(h,0xc0,0x46,0,28,page,64,3000)!=64) return NULL;
    uint32_t may=word(page+12);
    if ((may&0xffffff00u)!=0x55534200u) return NULL;
    if (!(may&1)) return key ? "This phone is already set up or has a key. On the phone: Settings, USB access, then Allow. Then try again."
                             : "USB access is off. On the phone: Settings, USB access, then Allow. If it is on already, unlock the phone once.";
    if (!(may&2)) return "The phone is locked. Unlock it and try again.";
    if (glass && !(may&4)) return "The phone is showing its passcode pad or a question. Answer it on the phone first.";
    return NULL;
}
static int transfer(libusb_device_handle *h, uint8_t dir, uint8_t op, uint32_t address,
                    unsigned char *data,uint16_t length) {
    int rc=control(h,dir,op,address&65535,address>>16,data,length,3000);
    if(rc==length)return 0;
    if(refused)return 1; // main says why
    fprintf(stderr,"USB request %02x at %u: %s (%d of %u)\n",op,address,
            rc<0?libusb_error_name(rc):"short transfer",rc,length);
    return 1;
}
static int status(libusb_device_handle *h,unsigned char b[24]) {
    if(transfer(h,0xc0,0x62,0,b,24)||memcmp(b,"VPKS",4))return 1;
    printf("Radio CRC %08x, catalog bank %u, inbox ID %u, %u/%u bytes\n",
           word(b+12),word(b+20),word(b+16),word(b+8),word(b+4));
    return 0;
}
static int stage(libusb_device_handle *h,const char *file) {
    FILE *f=fopen(file,"rb");
    if(!f){perror(file);return 1;}
    // A VPK2 record: 24-byte header, the image, then the 80-byte signature
    // trailer ("VSG1", key, version, target, signature). The handset verifies it.
    static unsigned char bytes[0x80000+24+80+1];
    size_t n=fread(bytes,1,sizeof bytes,f);
    int bad=ferror(f);fclose(f);
    if(!bad && n>=4 && !memcmp(bytes,"VPK1",4)) {
        fprintf(stderr,"Unsigned VPK1 package: rebuild it to get a signed VPK2\n");return 1;
    }
    if(bad || n<24+80 || n==sizeof bytes || memcmp(bytes,"VPK2",4) || word(bytes+16)!=n-24-80
       || word(bytes+20)!=crc(bytes+24,n-24-80) || memcmp(bytes+n-80,"VSG1",4)) {
        fprintf(stderr,"Invalid VioletOS package\n");return 1;
    }
    uint32_t sum=crc(bytes,n);
    unsigned char digest[]={sum,sum>>8,sum>>16,sum>>24};
    if(transfer(h,0x40,0x60,(uint32_t)n,digest,4))return 1;
    for(size_t pos=0;pos<n;pos+=40){
        uint16_t count=n-pos<40?(uint16_t)(n-pos):40;
        if(transfer(h,0x40,0x61,(uint32_t)pos,bytes+pos,count))return 1;
    }
    unsigned char reply[24];
    if(status(h,reply)||word(reply+4)!=n||word(reply+8)!=n||word(reply+16)!=word(bytes+8))return 1;
    printf("Staged package CRC %08x.\n",word(bytes+20));
    return 0;
}
static int activate_signed(libusb_device_handle *h, const char *signature) {
    FILE *file = fopen(signature, "rb");
    if (!file) { perror(signature); return 1; }
    unsigned char der[73];
    size_t n = fread(der, 1, sizeof der, file);
    int failed = ferror(file);
    fclose(file);
    if (failed || n <= 40 || n > 72) {
        fputs("Invalid P-256 signature length\n", stderr);
        return 1;
    }
    if (transfer(h,0x40,0x66,0,der,40) ||
        transfer(h,0x40,0x67,0,der+40,(uint16_t)(n-40))) return 1;
    return transfer(h,0x40,0x68,0,NULL,0);
}
// VIOLET_USB_PORT=BUS-PORT.PORT... picks one handset when several are attached
// (moto-debug lists them with VIOLET_USB_PORT=list); unset, any handset is used.
static void usb_port(libusb_device *dev, char *out, size_t size) {
  uint8_t ports[8];
  int n = libusb_get_port_numbers(dev, ports, 8);
  int at = snprintf(out, size, "%u", libusb_get_bus_number(dev));
  for (int i = 0; i < n && at > 0 && (size_t)at < size; i++)
    at += snprintf(out + at, size - at, i ? ".%u" : "-%u", ports[i]);
}
static int usb_port_wanted(libusb_device *dev) {
  const char *want = getenv("VIOLET_USB_PORT");
  if (!want || !*want || !strcmp(want, "list"))
    return 1;
  char path[64];
  usb_port(dev, path, sizeof path);
  return !strcmp(path, want);
}
int main(int argc,char **argv) {
    int radio = argc == 3 && !strcmp(argv[1], "activate-radio");
    int diagnostics = argc == 3 && !strcmp(argv[1], "activate-diagnostics");
    int confirm = argc == 3 && !strcmp(argv[1], "confirm-diagnostics");
    int activate = radio || diagnostics;
    if((argc!=2 && !activate && !confirm) || (!strcmp(argv[1],"--help"))){fputs("moto-package status | radio-state | stopwatch | provision-wpa2 | join-wifi | scan-wifi | reboot | reboot-bootloader | bt-state | audio-status | audio=HEX | camera-status | camera=HEX | display-status | camera-shot=FILE.pgm | camera-raw=FILE | open-log | open-run=PATH | open-push=NAME | screenshot[=SCALE] | FILE.vpk | activate-radio SIGNATURE | activate-diagnostics SIGNATURE | diagnostics-status | diagnostics-recovery | confirm-diagnostics GENERATION\n",stderr);return 2;}
    libusb_context *ctx;
    if(libusb_init(&ctx)<0)return 1;
    libusb_device **devices;
    ssize_t count=libusb_get_device_list(ctx,&devices);
    int rc=1; libusb_device_handle *chosen=NULL;
    for(ssize_t i=0;i<count;i++) {
        struct libusb_device_descriptor d;
        libusb_device_handle *h=NULL;
        if(libusb_get_device_descriptor(devices[i],&d)||d.idVendor!=0x1209||d.idProduct!=1||!usb_port_wanted(devices[i])||
           libusb_open(devices[i],&h)<0)continue;
        unsigned char name[64];
        if(libusb_get_string_descriptor_ascii(h,d.iProduct,name,sizeof name)>0 &&
           !strcmp((char*)name,"VioletOS Diagnostics")){
            if(chosen){libusb_close(h);libusb_close(chosen);chosen=NULL;break;}
            chosen=h;
        }else libusb_close(h);
    }
    if(count>=0)libusb_free_device_list(devices,1);
    if(chosen){
        unsigned char b[24];
        if (activate) {
            if (!status(chosen,b) && word(b+16) == (radio ? 7u : 21u))
                rc = activate_signed(chosen, argv[2]);
        } else if (!strcmp(argv[1], "diagnostics-status")) {
            rc = transfer(chosen, 0xc0, 0x6d, 0, b, 12) || memcmp(b,"VUD1",4);
            if (!rc) printf("Diagnostics CRC %08x, trial %u\n", word(b+4), word(b+8));
        } else if (!strcmp(argv[1], "diagnostics-recovery")) {
            rc = transfer(chosen, 0xc0, 0x6d, 0, b, 16) || memcmp(b,"VUD1",4);
            if (!rc) {
                const char *reasons[] = {"none", "Diagnostics fault", "confirmation timeout", "dependency fault"};
                uint32_t reason = word(b+12);
                printf("Last trial failure: %s\n", reason < 4 ? reasons[reason] : "unknown");
            }
        } else if (confirm) {
            char *end = NULL;
            unsigned long token = strtoul(argv[2], &end, 10);
            if (token && token <= UINT32_MAX && end && !*end)
                rc = transfer(chosen, 0x40, 0x6e, (uint32_t)token, NULL, 0);
        } else if (!strcmp(argv[1],"provision-wpa2")) {
            unsigned char payload[73];
            // nonce (4), SSID length (1), padded SSID (32), PMK (32), UTC seconds (4).
            if (fread(payload,1,sizeof payload,stdin)==sizeof payload &&
                fgetc(stdin)==EOF && payload[4] && payload[4]<=32 && word(payload)) {
                rc=transfer(chosen,0x40,0x6a,word(payload),payload+5,payload[4]) ||
                   transfer(chosen,0x40,0x6b,word(payload),payload+37,36);
            }
            for (size_t i=0;i<sizeof payload;i++) ((volatile unsigned char *)payload)[i]=0;
        } else if (!strcmp(argv[1],"radio-state")) {
            // Radio's progress words 5-15; word 10 is its stage (70-73: rejoining Wi-Fi; 74: gave up, left for a fresh scan and join).
            unsigned char r[52];
            rc=control(chosen,0xc0,0x53,0,0,r,52,3000)!=52 || memcmp(r,"VRD2",4);
            if (!rc) printf("Radio stage %u; words 5-9 %08x %08x %08x, 8-9 %08x %08x, 11-15 %08x %08x %08x %08x %08x\n",
                            word(r+28),word(r+4),word(r+8),word(r+12),word(r+20),word(r+24),word(r+32),word(r+36),word(r+40),word(r+44),word(r+48));
        } else if (!strcmp(argv[1],"stopwatch")) {
            rc=transfer(chosen,0xc0,0x64,0,b,8) || memcmp(b,"VSW1",4);
            if (!rc) printf("Saved stopwatch: %u.%u seconds\n",word(b+4)/10,word(b+4)%10);
        } else if (!strcmp(argv[1],"join-wifi")) {
            // A step the handset reports as failed is tried again, a second later (a lost
            // handshake frame looks like a wrong key): MOTO_WIFI_TRIES joins in a row, 3 by default.
            int tries=getenv("MOTO_WIFI_TRIES") ? atoi(getenv("MOTO_WIFI_TRIES")) : 3;
            for (int attempt=1;;attempt++) {
                unsigned failed=0;
                uint32_t token=arc4random_uniform(UINT32_MAX)+1;
                token&=0x7fffffffu;
                if (!token) token=1;
                unsigned char result[44];
                if (!transfer(chosen,0x40,0x6c,token,NULL,0)) {
                    time_t until=time(NULL)+(getenv("MOTO_WIFI_WAIT") ? atoi(getenv("MOTO_WIFI_WAIT")) : 85);
                    while(time(NULL)<until) {
                        if(transfer(chosen,0xc0,0x58,0,result,sizeof result)) break;
                        unsigned state=word(result+4);
                        if(word(result)==token && state) {
                            if(state==1) {printf("Moto HTTPS UUID: %.36s\n",(char *)result+8);rc=0;}
                            else {fprintf(stderr,"Moto Wi-Fi step failed (%u)\n",state);failed=state;}
                            break;
                        }
                        usleep(250000);
                    }
                    if(time(NULL)>=until) fputs("Timed out waiting for the handset Wi-Fi result\n",stderr);
                }
                // Not after a timeout or a USB error, and not without a key (50), which cannot succeed.
                if (!failed || failed==50 || attempt>=tries) break;
                fprintf(stderr,"Joining again (%d of %d)\n",attempt+1,tries);
                sleep(1);
            }
        } else if (!strcmp(argv[1],"bt-state")) {
            // Radio's Bluetooth words (targets/moto-g-pure/bt.rs), then the first bytes the controller sent.
            unsigned char page[64], extra[64];
            rc=control(chosen,0xc0,0x74,0,0,page,64,3000)!=64 ||
               control(chosen,0xc0,0x74,0,1,extra,64,3000)!=64;
            if (!rc) {
                static const char *states[]={"off","starting","on","failed"};
                unsigned state=word(page+4);
                printf("magic %08x state %s error %08x address %04x%08x version %08x %08x\n",word(page),
                       state<4?states[state]:"?",word(page+8),word(page+52),word(page+48),word(page+56),word(page+60));
                printf("commands %u/%u events %u/%u dropped %u; stp rx %u tx %u bad %u\n",word(page+20),word(page+16),
                       word(page+28),word(page+24),word(page+32),word(page+36),word(page+40),word(page+44));
                unsigned total=word(extra); if (total>1024) total=1024;
                for (uint16_t p=8;p<24 && !rc && (p-8)*64u<total;p++) {
                    rc=control(chosen,0xc0,0x74,0,p,page,64,3000)!=64;
                    for (unsigned i=0;i<64 && (p-8)*64u+i<total && !rc;i++) printf("%02x%s",page[i],i%32==31?"\n":" ");
                }
                printf("\n");
            }
        } else if (!strcmp(argv[1],"audio-status")) {
            // Ninety-six status words from the Audio process, printed one per line.
            // Images from before the microphone answer only the first 64.
            unsigned char page[64];
            rc=0;
            for (uint16_t p=0;p<6 && !rc;p++) {
                rc=control(chosen,0xc0,0x4f,0,p,page,64,3000)!=64;
                if (rc && p>=4) { rc=0; refused=0; break; }
                for (unsigned i=0;i<16 && !rc;i++) printf("%2u %08x\n",p*16+i,word(page+4*i));
            }
        } else if (!strncmp(argv[1],"audio=",6)) {
            uint32_t request=(uint32_t)strtoul(argv[1]+6,NULL,16);
            rc=transfer(chosen,0x40,0x4e,request,NULL,0);
            if (!rc) printf("Audio request %08x sent.\n",request);
        } else if (!strcmp(argv[1],"display-status")) {
            // Display's status page (services/display/process.rs publish): the
            // frame budget, the hardware layer and DISP_OVL0's and SMI larb0's
            // registers as they read now.
            static unsigned char d[36*64];
            rc=0;
            for (uint16_t p=0;p<28 && !rc;p++) rc=control(chosen,0xc0,0x46,0,p,d+64*p,64,3000)!=64;
            // The supervisor's record of the M4U (words 512-518), a page Display
            // cannot write; an image older than it answers no such index.
            int m4u_record=!rc && libusb_control_transfer(chosen,0xc0,0x46,0,64,d+64*32,64,3000)==64;
            #define W(i) word(d+4*(i))
            if (!rc && !W(0) && why_refused(chosen,0,1)) { refused=1; refused_op=0x46; rc=1; } // zeros
            if (!rc && W(0)!=0x31534456) { fputs("Display has not written its status page (an older image?)\n",stderr); rc=1; }
            if (!rc) {
                unsigned flags=W(2), rate=W(6)?W(6):1, frames=W(7);
                printf("sequence %u\noverlay build %s, engine as expected %s, layer %s",W(1),flags&1?"yes":"no",flags&2?"yes":"no",flags&4?"on":"off");
                if (flags&4) printf(" (OVL0 layer %u, rows %u-%u)",(flags>>8)&15,W(3)>>16,W(3)&0xffff);
                if ((flags>>16)&15) printf("; at start, turned off layer mask %x left on over the Open Runtime's surface",(flags>>16)&15);
                printf("\ncompositions %u (%u by the layer, no copy), over %u ms budget %u\n",frames,W(4),8u,W(8));
                printf("last %u us, worst %u us, average %u us, %u kpixels\n",W(9)*1000/rate,W(10)*1000/rate,
                       frames?(unsigned)((unsigned long long)W(11)*1000/rate/frames):0,W(12));
                printf("OVL0 EN %08x ROI %08x DATAPATH %08x SRC_CON %08x\n",W(16+3),W(16+8),W(16+9),W(16+11));
                for (unsigned n=0;n<4;n++)
                    printf("  L%u CON %08x SIZE %08x OFFSET %08x PITCH %08x ADDR %08x RDMA %08x GMC %08x\n",n,
                           W(16+12+8*n),W(16+14+8*n),W(16+15+8*n),W(16+17+8*n),W(144+8*n),W(16+48+8*n),W(16+50+8*n));
                printf("front surface %s, waiting %s; flips %u (late %u), end-of-frame interrupts %u (stray %u)\n",
                       (W(15)&0xff)==0xff?"none":(W(15)&0xff)?"1":"0",((W(15)>>8)&0xff)==0xff?"none":((W(15)>>8)&0xff)?"1":"0",
                       W(13)&0xffff,W(13)>>16,W(14)&0xffff,W(14)>>16);
                printf("M4U PT_BASE %08x CTRL %08x IVRP %08x VLD_PA_RNG %08x INT %08x %08x FAULT %08x VA %08x PA %08x ID %08x\n",
                       W(272),W(336+4),W(336+5),W(336+6),W(336+8),W(336+9),W(336+13),W(336+15),W(336+16),W(336+20));
                if (!m4u_record) printf("M4U: no record from the supervisor (an older image?)\n");
                else {
                    printf("M4U set up by the supervisor: table %08x, protect page %08x, display ports translated %x; DISP_OVL0 %s\n",
                           W(512),W(513),W(514),flags&8?"writable (confined)":"not written by Display (copies)");
                    if (W(512)) printf("M4U faults since boot %u, the last: ST1 %08x VA %08x ID %08x (larb %u port %u)\n",W(515),W(516),W(517),W(518),(W(518)>>7)&7,(W(518)>>2)&31);
                }
                if (W(440)) printf("confinement probe of %08x: faults before ST1 %08x VA %08x PA %08x ID %08x, after ST1 %08x VA %08x PA %08x ID %08x\n",
                       W(440),W(432),W(433),W(434),W(435),W(436),W(437),W(438),W(439));
                // (9 Dec) word 443: the backlight Settings asked for last, whether the board drove
                // the panel with it, and how often it was asked (process.rs set_brightness)
                if (W(443)>>16) printf("backlight asked %u%% (%s), %u times\n",W(443)&0xff,W(443)&0x100?"sent to the panel":"NOT driven on this board yet",W(443)>>16);
                const char *names[]={"OVL0 0x000","OVL0 0xf40","OVL0 0x200","larb0 0x000","larb0 0x380","M4U 0x000","M4U 0x100",
                                     "at start: M4U 0x000","at start: sysirq 0xa80","at start: larb0 0x380"};
                const unsigned at[]={16,144,176,240,256,272,336,368,400,420}, count[]={128,32,64,16,16,64,32,32,20,8};
                for (unsigned b=0;b<10;b++) {
                    printf("%s:",names[b]);
                    for (unsigned i=0;i<count[b];i++) printf("%s%08x",i%8?" ":"\n  ",W(at[b]+i));
                    putchar('\n');
                }
            }
            #undef W
        } else if (!strcmp(argv[1],"camera-status")) {
            // Ninety-six status words from the Camera process, one per line.
            unsigned char page[64];
            rc=0;
            for (uint16_t p=0;p<6 && !rc;p++) {
                rc=control(chosen,0xc0,0x43,0,p,page,64,3000)!=64;
                for (unsigned i=0;i<16 && !rc;i++) printf("%2u %08x\n",p*16+i,word(page+4*i));
            }
        } else if (!strncmp(argv[1],"camera=",7)) {
            uint32_t request=(uint32_t)strtoul(argv[1]+7,NULL,16);
            rc=transfer(chosen,0x40,0x44,request,NULL,0);
            if (!rc) printf("Camera request %08x sent.\n",request);
        } else if (!strncmp(argv[1],"camera-shot=",12)) {
            // Camera's 160 x 90 grey preview of a recent frame, as a PGM.
            static unsigned char preview[160*90];
            unsigned char chunk[64];
            rc=0;
            for (uint16_t c=0;c*64<sizeof(preview) && !rc;c++) {
                rc=control(chosen,0xc0,0x42,0,c,chunk,64,3000)!=64;
                if (!rc) memcpy(preview+c*64,chunk,c*64+64<=sizeof(preview)?64:sizeof(preview)-c*64);
            }
            FILE *out=rc?NULL:fopen(argv[1]+12,"wb");
            if (out) {
                fprintf(out,"P5\n160 90\n255\n");
                fwrite(preview,1,sizeof(preview),out);
                fclose(out);
                printf("Wrote %s\n",argv[1]+12);
            } else if (!rc) rc=1;
        } else if (!strncmp(argv[1],"camera-raw=",11)) {
            // Camera's whole 64 KiB preview window, raw.
            static unsigned char window[65536];
            rc=0;
            for (uint16_t c=0;c<1024 && !rc;c++)
                rc=control(chosen,0xc0,0x42,0,c,window+c*64,64,3000)!=64;
            FILE *out=rc?NULL:fopen(argv[1]+11,"wb");
            if (out) { fwrite(window,1,sizeof(window),out); fclose(out); printf("Wrote %s\n",argv[1]+11); }
            else if (!rc) rc=1;
        } else if (!strcmp(argv[1],"open-log")) {
            // The Open Runtime's 4 KiB log ring: magic, bytes written, then text.
            unsigned char ring[4096];
            rc=0;
            for (uint16_t c=0;c<64 && !rc;c++)
                rc=control(chosen,0xc0,0x4d,0,c,ring+64*c,64,3000)!=64;
            if (!rc && !memcmp(ring,"OLOG",4)) {
                uint32_t head=word(ring+4), size=4088, start=head>size?head%size:0, n=head>size?size:head;
                for (uint32_t i=0;i<n;i++) putchar(ring[8+(start+i)%size]);
            } else if (!rc) { fputs("The Open Runtime has not started.\n",stderr); rc=1; }
            unsigned char fault[56];
            if (control(chosen,0xc0,0x4b,0,0,fault,56,3000)==56) {
                if (!memcmp(fault,"FALT",4))
                    printf("Open Runtime fault: label %u, words %08x %08x %08x %08x\n",word(fault+4),word(fault+8),word(fault+12),word(fault+16),word(fault+20));
                fprintf(stderr,"Open Runtime setup: stage %u, slots %#x, loader %s, image %u bytes\n",word(fault+24),word(fault+28),
                        word(fault+32)==0x4e45504f?"OPEN":"refused",word(fault+36));
                if (word(fault+32)!=0x4e45504f)
                    fprintf(stderr,"First reservation in the window: %#010x, %#x bytes; ramdisk %#010x-%#010x\n",
                            word(fault+40),word(fault+44),word(fault+48),word(fault+52));
            }
        } else if (!strncmp(argv[1],"bundle-push=",12)) {
            // bundle-push=NAME[:TITLE] < FILE.vbdl streams a VBDL1 RO bundle into userdata.
            const char *spec = argv[1] + 12;
            const char *colon = strchr(spec, ':');
            char full[192];
            int fl;
            if (colon) {
                int nlen = (int)(colon - spec);
                fl = snprintf(full, sizeof full, "bundle/%.*s\t%s", nlen, spec, colon + 1);
            } else {
                fl = snprintf(full, sizeof full, "bundle/%s", spec);
            }
            rc = fl < 8 || fl >= (int)sizeof full;
            int use_bulk = 0;
            struct libusb_config_descriptor *cfg = NULL;
            if (!rc && libusb_get_active_config_descriptor(libusb_get_device(chosen), &cfg) == 0) {
                if (cfg->bNumInterfaces > 0 && cfg->interface[0].num_altsetting > 0) {
                    const struct libusb_interface_descriptor *id = &cfg->interface[0].altsetting[0];
                    for (int e = 0; e < id->bNumEndpoints; e++) {
                        if (id->endpoint[e].bEndpointAddress == 0x01 && (id->endpoint[e].bmAttributes & 3) == 2) {
                            if (libusb_claim_interface(chosen, 0) == 0) use_bulk = 1;
                            break;
                        }
                    }
                }
                libusb_free_config_descriptor(cfg);
            }
            static unsigned char block_buf[65536];
            size_t total = 0;
            for (; !rc; ) {
                size_t block = 0;
                while (block < sizeof block_buf) {
                    size_t got = fread(block_buf + block, 1, sizeof block_buf - block, stdin);
                    if (!got) break;
                    block += got;
                }
                if (block == 0 && total == 0) {
                    fputs("bundle-push=NAME[:TITLE] < FILE.vbdl (empty input)\n", stderr);
                    rc = 1;
                    break;
                }
                if (block && use_bulk) {
                    if (control(chosen, 0x40, 0x4b, 0, 0, NULL, 0, 3000) < 0) { rc = 1; break; }
                    int xfer = 0;
                    int r = libusb_bulk_transfer(chosen, 0x01, block_buf, (int)block, &xfer, 5000);
                    if (r != 0 || xfer != (int)block) {
                        fprintf(stderr, "\nbulk transfer failed (%d, %d of %zu)\n", r, xfer, block);
                        rc = 1;
                        break;
                    }
                } else {
                    for (size_t pos = 0; !rc && pos < block; pos += 4096) {
                        uint16_t count = block - pos < 4096 ? (uint16_t)(block - pos) : 4096;
                        rc = transfer(chosen, 0x40, 0x4a, (uint32_t)pos, block_buf + pos, count);
                    }
                }
                unsigned char commit[208] = {0}, state[12];
                uint32_t fields[2] = {(uint32_t)total, (uint32_t)block};
                memcpy(commit, fields, 8);
                memcpy(commit + 8, full, (size_t)fl);
                if (rc || control(chosen, 0xc0, 0x48, 0, 0, state, 12, 3000) != 12) { rc = 1; break; }
                uint32_t serial = word(state) + 1;
                rc = transfer(chosen, 0x40, 0x49, 0, commit, (uint16_t)(8 + fl));
                for (int tries = 0; !rc; tries++) {
                    if (control(chosen, 0xc0, 0x48, 0, 0, state, 12, 3000) == 12 && word(state + 4) == serial) {
                        rc = word(state + 8) != 0;
                        if ((refused = word(state + 8) == 2)) refused_op = 0x49;
                        break;
                    }
                    if (refused) { rc = 1; break; }
                    if (tries > 2000) { fputs("The Open Runtime did not take the bundle block\n", stderr); rc = 1; break; }
                    usleep(5000);
                }
                if (rc && total) fputc('\n', stderr);
                if (rc || !block) break;
                total += block;
                fprintf(stderr, "\r%zu KiB", total >> 10);
            }
            if (!rc) printf("\nInstalled bundle /apps/%.*s (%zu bytes) to userdata.\n",
                            colon ? (int)(colon - spec) : (int)strlen(spec), spec, total);
        } else if (!strncmp(argv[1],"open-push=",10) || !strncmp(argv[1],"data-push=",10)) {
            // open-push=NAME writes into /apps/NAME; data-push=RELPATH writes into /data/RELPATH (persisted).
            int is_data = !strncmp(argv[1],"data-push=",10);
            char full[192];
            int fl = is_data ? snprintf(full, sizeof full, "data/%s", argv[1]+10)
                             : snprintf(full, sizeof full, "%s", argv[1]+10);
            static unsigned char file[64<<20];
            size_t size=fread(file,1,sizeof file,stdin);
            rc=fl<1||fl>=(int)sizeof full||(!is_data && fl>31)||!size||size==sizeof file;
            if (rc) fputs("open-push=NAME | data-push=RELPATH < FILE (under 64 MiB)\n",stderr);
            // Detect High-Speed Bulk OUT endpoint (EP1 OUT = 0x01) if supported by the handset.
            int use_bulk = 0;
            struct libusb_config_descriptor *cfg = NULL;
            if (!rc && libusb_get_active_config_descriptor(libusb_get_device(chosen), &cfg) == 0) {
                if (cfg->bNumInterfaces > 0 && cfg->interface[0].num_altsetting > 0) {
                    const struct libusb_interface_descriptor *id = &cfg->interface[0].altsetting[0];
                    for (int e = 0; e < id->bNumEndpoints; e++) {
                        if (id->endpoint[e].bEndpointAddress == 0x01 && (id->endpoint[e].bmAttributes & 3) == 2) {
                            if (libusb_claim_interface(chosen, 0) == 0) use_bulk = 1;
                            break;
                        }
                    }
                }
                libusb_free_config_descriptor(cfg);
            }
            // Blocks of up to 64 KiB, then an empty block at the end, which
            // swaps the staged copy into place (or syncs /data to eMMC).
            for (size_t at=0; !rc; at+=65536) {
                size_t block=at>=size?0:size-at<65536?size-at:65536;
                if (block && use_bulk) {
                    if (control(chosen, 0x40, 0x4b, 0, 0, NULL, 0, 3000) < 0) { rc = 1; break; }
                    int xfer = 0;
                    int r = libusb_bulk_transfer(chosen, 0x01, file + at, (int)block, &xfer, 5000);
                    if (r != 0 || xfer != (int)block) {
                        fprintf(stderr, "\nbulk transfer failed (%d, %d of %zu)\n", r, xfer, block);
                        rc = 1;
                        break;
                    }
                } else {
                    for (size_t pos=0; !rc && pos<block; pos+=4096) {
                        uint16_t count=block-pos<4096?(uint16_t)(block-pos):4096;
                        rc=transfer(chosen,0x40,0x4a,(uint32_t)pos,file+at+pos,count);
                    }
                }
                unsigned char commit[208]={0}, state[12];
                uint32_t fields[2]={(uint32_t)(block?at:size),(uint32_t)block};
                memcpy(commit,fields,8);
                memcpy(commit+8,full,(size_t)fl);
                if (rc || control(chosen,0xc0,0x48,0,0,state,12,3000)!=12) { rc=1; break; }
                uint32_t serial=word(state)+1;
                rc=transfer(chosen,0x40,0x49,0,commit,(uint16_t)(8+fl));
                for (int tries=0; !rc; tries++) {
                    if (control(chosen,0xc0,0x48,0,0,state,12,3000)==12 && word(state+4)==serial) {
                        rc=word(state+8)!=0;
                        if ((refused=word(state+8)==2)) refused_op=0x49;
                        break;
                    }
                    if (refused) { rc=1; break; }
                    if (tries>5000) { fputs("The Open Runtime did not take the block\n",stderr); rc=1; }
                    usleep(use_bulk ? 300 : 2000);
                }
                if (rc && at) fputc('\n',stderr);
                if (rc || !block) break;
                fprintf(stderr,"\r%zu of %zu KiB",(at+block)>>10,size>>10);
            }
            if (use_bulk) libusb_release_interface(chosen, 0);
            if (!rc) {
                if (is_data) printf("\nSaved /%s (%zu bytes) to /data.\n",full,size);
                else printf("\nInstalled /apps/%s (%zu bytes) until the next restart.\n",full,size);
            }
        } else if (!strncmp(argv[1],"open-run=",9)) {
            size_t n=strlen(argv[1]+9);
            rc=n<1||n>40||transfer(chosen,0x40,0x4c,0,(unsigned char *)argv[1]+9,(uint16_t)n);
            if (!rc) printf("Asked the Open Runtime to start %s.\n",argv[1]+9);
        } else if (!strncmp(argv[1],"screenshot",10)) {
            // screenshot[=SCALE] writes the screen, scaled down by SCALE (default 2), as a PPM
            // to standard output, one strip at a time through the install window.
            unsigned scale=argv[1][10]=='='?(unsigned)atoi(argv[1]+11):2;
            if (scale<1||scale>8) scale=2;
            unsigned w=720/scale, h=1600/scale, per=(65536-32)/(w*2);
            static unsigned char image[720*1600*3], strip[65536];
            rc=0;
            for (unsigned k=0; !rc && k*per<h; k++) {
                uint32_t nonce=arc4random_uniform(0x7fffffff)+1;
                char request[40];
                int n=snprintf(request,sizeof request,"@shot %u %u %u",k,scale,nonce);
                rc=transfer(chosen,0x40,0x4c,0,(unsigned char *)request,(uint16_t)n);
                int ready=0;
                for (int tries=0; !rc && tries<2000 && !ready; tries++) {
                    if (control(chosen,0xc0,0x47,0,0,strip,64,3000)!=64) { rc=1; break; }
                    ready=!memcmp(strip,"SHOT",4) && word(strip+4)==nonce;
                    if (!ready) usleep(1000);
                }
                if (!rc && !ready) { fputs("The Open Runtime did not answer the screenshot request\n",stderr); rc=1; }
                unsigned rows=ready?word(strip+28):0, bytes=32+rows*w*2;
                for (uint16_t c=1; !rc && c*64u<bytes; c++)
                    rc=control(chosen,0xc0,0x47,0,c,strip+64*c,64,3000)!=64;
                for (unsigned i=0; !rc && i<rows*w; i++) {
                    unsigned v=strip[32+2*i]|strip[33+2*i]<<8, at=(k*per*w+i)*3;
                    image[at]=(unsigned char)((v>>11)<<3); image[at+1]=(unsigned char)(((v>>5)&63)<<2); image[at+2]=(unsigned char)((v&31)<<3);
                }
            }
            if (!rc) { printf("P6\n%u %u\n255\n",w,h); fwrite(image,3,(size_t)w*h,stdout); }
        } else if (!strcmp(argv[1],"scan-wifi")) {
            rc=transfer(chosen,0x40,0x69,0,NULL,0);
            if (!rc) puts("Scan requested. Read the result with moto-debug.");
        } else if (!strcmp(argv[1],"reboot-bootloader")) {
            rc=transfer(chosen,0x40,0x70,0,NULL,0);
            if (!rc) puts("Fastboot reboot requested. Wait for the bootloader with fastboot devices.");
        } else if (!strcmp(argv[1],"reboot")) {
            rc=transfer(chosen,0x40,0x65,0,NULL,0);
            if (!rc) puts("Reboot requested. Verify USB reconnect and check the active catalog.");
        } else {
            rc=!strcmp(argv[1],"status")?status(chosen,b):stage(chosen,argv[1]);
        }
        if (rc && refused) {
            const char *why=why_refused(chosen, !strncmp(argv[1],"data-push=.publish-",19), !strncmp(argv[1],"screenshot",10)||!strcmp(argv[1],"display-status"));
            if (why) { fprintf(stderr,"%s\n",why); rc=4; }
            else fprintf(stderr,"The phone refused USB request %02x\n",refused_op);
        }
        libusb_close(chosen);
    }else fprintf(stderr,"Connect one VioletOS handset with USB diagnostics.\n");
    libusb_exit(ctx);return rc;
}
