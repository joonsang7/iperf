/* Native terminal renderer for qos-auto JSON Lines. No browser or HTTP server.
 * The reader runs separately so slow terminals never block packet processing. */
#include "qos.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

enum { WIDTH=110, MAX_ECHO=TOTAL_PROBES };
typedef struct { double raw[WIDTH]; int n; } Trace;
typedef struct {
    double samples[MAX_ECHO], sent[TRIALS], jitter[TRIALS], loss;
    int count, n, valid, jitter_count;
} Result;

static Trace tx, echo, search_trace;
static Result results[2][STAGES];
static double targets[STAGES], loss_limit, p95_limit, target, best;
static int phase=-1, stage, attempt, completed, failed, pause_test, nsteps;
static int cols=80, height=24, ansi, color, replay, snapshot, seen_echo;
static int packets;
static char last[100]="Waiting for the first measurement";
#define KEY(o,k) cJSON_GetObjectItemCaseSensitive((o),(k))
#define NUM(o,k) cJSON_GetNumberValue(KEY((o),(k)))

static const char *ink(int code)
{
    if (!color) return "";
    switch (code) {
        case 1: return "\033[1;38;5;81m";
        case 2: return "\033[1;38;5;78m";
        case 3: return "\033[1;38;5;215m";
        case 4: return "\033[38;5;245m";
        case 5: return "\033[1;38;5;204m";
        default: return "\033[0m";
    }
}
static void push(Trace *t,double v)
{
    if (!isfinite(v) || v<0) return;
    if (t->n==WIDTH) {
        memmove(t->raw,t->raw+1,(WIDTH-1)*sizeof(double));
        t->n--;
    }
    t->raw[t->n++]=v;
}
static int order(const void *a,const void *b)
{
    double x=*(const double*)a,y=*(const double*)b;
    return (x>y)-(x<y);
}
static double quantile(const double *v,int n,int pct)
{
    if (n<1) return NAN;
    double sorted[MAX_ECHO];
    memcpy(sorted,v,n*sizeof(double));
    qsort(sorted,n,sizeof(double),order);
    return sorted[(n*pct+99)/100-1];
}
static void add_trial(int i, const cJSON *d)
{
    Result *r=&results[phase][i];
    if (r->count>=TRIALS || cJSON_GetArraySize(KEY(d,"rtt_ms"))!=PROBES ||
        !isfinite(NUM(d,"loss_pct")) || NUM(d,"loss_pct")<0 || NUM(d,"loss_pct")>100) {
        failed=1;
        return;
    }
    int old=r->n;
    const cJSON *s;
    cJSON_ArrayForEach(s,KEY(d,"rtt_ms")) {
        if (cJSON_IsNull(s)) continue;
        if (!cJSON_IsNumber(s) || !isfinite(s->valuedouble) ||
            s->valuedouble<0 || s->valuedouble>TIMEOUT_MS) {
            failed=1;
            return;
        }
        if (r->n<MAX_ECHO) {
            r->samples[r->n++]=s->valuedouble;
            if (!seen_echo) push(&echo,s->valuedouble);
        }
    }
    seen_echo=0;
    double sent=NUM(d,"sent_bps");
    if (!r->count) r->valid=1;
    if (!isfinite(sent) ||
        fabs(sent-targets[i])>0.05*targets[i]) r->valid=0;
    r->sent[r->count++]=sent;
    if (r->count==TRIALS && 100*r->n < MIN_REPLY_PCT*MAX_ECHO) r->valid=0;
    r->loss=fmax(r->loss,NUM(d,"loss_pct"));
    if(cJSON_IsNumber(KEY(d,"jitter_ms"))) r->jitter[r->jitter_count++]=NUM(d,"jitter_ms");
    stage=i;
    attempt=r->count;
    if (i) {
        char jitter[32]="--";
        if (cJSON_IsNumber(KEY(d,"jitter_ms")))
            snprintf(jitter,sizeof jitter,"%.4f ms",NUM(d,"jitter_ms"));
        snprintf(last,sizeof last,"Last trial   RX %.4f Mbps   Loss %.3f%%   Jitter %s",
                 NUM(d,"received_bps")/1e6, NUM(d,"loss_pct"),jitter);
    }
    else snprintf(last,sizeof last,"Idle trial   %d/%d echo replies",r->n-old,PROBES);
}
static void process(cJSON *event)
{
    const char *k=cJSON_GetStringValue(KEY(event,"type"));
    if (!k) { failed=1; return; }
    cJSON *d=KEY(event,"data");
    int i=cJSON_IsNumber(KEY(event,"stage"))?KEY(event,"stage")->valueint:0;
    if (!strcmp(k,"interval")) {
        push(&tx,NUM(d,"bits_per_second")/1e6);
        if (cJSON_IsNumber(KEY(d,"packets"))) packets=KEY(d,"packets")->valueint;
    } else if (!strcmp(k,"echo")) {
        seen_echo=1;
        push(&echo,cJSON_GetNumberValue(d));
    } else if (!strcmp(k,"testing")) {
        target=NUM(d,"target_bps")/1e6;
        loss_limit=NUM(d,"loss_limit_pct");
        p95_limit=NUM(d,"p95_limit_ms");
    } else if (!strcmp(k,"candidate")) {
        const char *v=cJSON_GetStringValue(KEY(d,"verdict"));
        double loss=0;
        cJSON *item;
        cJSON_ArrayForEach(item,KEY(d,"loss_pct")) loss=fmax(loss,cJSON_GetNumberValue(item));
        push(&search_trace,target);
        nsteps++;
        snprintf(last,sizeof last,"Step %d   %.4f Mbps   Max loss %.3f%%   %s",
                 nsteps,target,loss,v&&!strcmp(v,"PASS")?"PASS":v&&!strcmp(v,"FAIL")?"FAIL":"CHECK");
    } else if (!strcmp(k,"plan") || !strcmp(k,"profile")) {
        for(int j=0;j<STAGES;j++) {
            double bps=cJSON_GetNumberValue(cJSON_GetArrayItem(KEY(d,"target_bps"),j));
            if (!isfinite(bps) || bps<0 || (phase>=0 && bps!=targets[j])) {
                failed=1;
                return;
            }
            targets[j]=bps;
        }
        best=targets[4]/1e6; loss_limit=NUM(d,"loss_limit_pct"); p95_limit=NUM(d,"p95_limit_ms");
        if (!strcmp(k,"profile")) {
            if (phase>=1) { failed=1; return; }
            phase++;
            stage=0; attempt=1; pause_test=0; target=0; tx.n=echo.n=packets=0;
            snprintf(last,sizeof last,"Idle baseline   waiting for echo replies");
        }
    } else if (!strcmp(k,"start_trial") && i>=0 && i<STAGES && phase>=0) {
        seen_echo=0;
        stage=i; attempt=cJSON_IsNumber(d)?d->valueint:0; target=targets[i]/1e6;
    } else if (!strcmp(k,"trial") && i>=0 && i<STAGES && phase>=0) {
        add_trial(i,d);
    } else if (!strcmp(k,"pause")) pause_test=1;
    else if (!strcmp(k,"done")) completed=1;
    else if (!strcmp(k,"error")) failed=1;
}

static void nl(void)
{
    fputs(ansi?"\033[K\r\n":"\n",stdout);
}
static void plot_trace(const Trace *t, int rows, int shade, const char *name, const char *unit)
{
    int width=cols-14,first=t->n>width?t->n-width:0;
    double top=0;
    for (int j=first;j<t->n;j++) top=fmax(top,t->raw[j]);
    printf(" %s%-10s%s",ink(shade),name,ink(0));
    if (!t->n) printf("  --");
    else printf("  %9.4f %-4s    peak %9.4f %s",t->raw[t->n-1],unit,top,unit);
    if (t==&tx && t->n && cols>=78) printf("    %d pkt",packets);
    nl();
    const char *tiles[]={" ","▁","▂","▃","▄","▅","▆","▇","█"};
    for(int y=rows-1;y>=0;y--) {
        if (y==rows-1) printf(" %8.4g ",top);
        else if(!y) printf("        0 ");
        else printf("          ");
        printf("%s│%s",ink(4),ink(shade));
        for(int x=0;x<width;x++) {
            int idx=first+x;
            if(idx<t->n && top>0) {
                int v=(int)round(t->raw[idx]/top*8*rows)-y*8;
                if (t->raw[idx]>0 && y==0 && v==0) v=1;
                fputs(tiles[v>8?8:v<0?0:v],stdout);
            } else putchar(' ');
        }
        printf("%s│%s",ink(4),ink(0)); nl();
    }
}
static void cell(double v)
{
    if (isfinite(v)) printf("%9.4f",v);
    else printf("%9s","--");
}
static void table(void)
{
    printf(" Load    Mbps  %sP95 Before%s %sP95 After%s    Delta   Loss%%   Jitter  B/A",ink(1),ink(0),ink(2),ink(0));nl();
    for(int i=0;i<STAGES;i++) {
        Result *a=&results[0][i], *b=&results[1][i], *r=b->count?b:a;
        double x=quantile(a->samples,a->n,95),y=quantile(b->samples,b->n,95);
        int match=a->valid&&b->valid&&a->count==TRIALS&&b->count==TRIALS;
        for(int j=0;j<TRIALS;j++)
            if(fabs(a->sent[j]-b->sent[j])>0.05*targets[i]) match=0;
        printf("%s%3d%% %7.3f  ", i==stage&&!completed?">":" ",25*i,targets[i]/1e6);
        cell(a->count==TRIALS&&!a->valid?NAN:x); printf(" "); cell(b->count==TRIALS&&!b->valid?NAN:y); cell(match?y-x:NAN);
        if(i&&r->count)printf(" %7.3f",r->loss);else printf("%8s","--");
        cell(quantile(r->jitter,r->jitter_count,50));
        printf("  ");
        for(int j=0;j<2;j++){
            Result *q=&results[j][i];
            double p=quantile(q->samples,q->n,95);
            int status=q->count<TRIALS?0:!q->valid?3:
                q->loss<=loss_limit&&p<=p95_limit?2:5;
            printf("%s%s%s%s",ink(status),status==0?"-":status==2?"P":status==3?"?":"F",ink(0),j?"":"/");
        }
        nl();
    }
}

static void draw(void)
{
    struct winsize ws={0};
    if (ioctl(1,TIOCGWINSZ,&ws)==0 && ws.ws_col && ws.ws_row) {
        cols=ws.ws_col; height=ws.ws_row;
    }
    if(cols>WIDTH+14)cols=WIDTH+14;
    if(ansi) printf("\033[H");
    if(cols<72||height<22) {
        printf("iperf3 QoS  %s",completed?"DONE":failed?"ERROR":replay?"REPLAY":"LIVE");nl();
        if (cols>=34 && height>=9) {
            int rows=height>=14?3:1;
            Trace *traces[]={&tx,phase<0?&search_trace:&echo};
            for (int i=0;i<2;i++) {
                Trace *t=traces[i];
                printf("%s %.4f %s",i?(phase<0?"Search":"RTT"):"TX",
                     t->n?t->raw[t->n-1]:0,i&&phase>=0?"ms":"Mbps");nl();
                int width=cols-14, first=t->n>width?t->n-width:0;
                double peak=0;
                for(int j=first;j<t->n;j++) peak=fmax(peak,t->raw[j]);
                for(int y=rows-1;y>=0;y--) {
                    printf(" %s",ink(i?2:1));
                    for(int j=first;j<t->n;j++) {
                        int v=peak>0?(int)ceil(8*rows*t->raw[j]/peak)-8*y:0;
                        const char *glyph[]={" ","▁","▂","▃","▄","▅","▆","▇","█"};
                        fputs(glyph[v>8?8:v<0?0:v],stdout);
                    }
                    printf("%s",ink(0));nl();
                }
            }
        }
        printf("%s",pause_test?"Press Enter to continue":"Full view: 72 x 22");
        if(ansi)printf("\033[J");
        fflush(stdout);return;
    }
    const char *state=failed?"ERROR":completed?"DONE":pause_test?"PAUSED":replay?"REPLAY":"LIVE";
    printf(" %siperf3 QoS%s    %s%-6s%s    ",ink(1),ink(0),ink(failed?5:2),state,ink(0));
    if (phase<0) printf("SEARCH Candidate %.4g Mbps",target);
    else printf("%s    Load %3d%%    Trial %d/3    %.4g Mbps",phase?"AFTER":"BEFORE",stage*25,attempt,target);
    nl();
    printf(" Limits   loss <= %g%%    P95 <= %g ms",loss_limit,p95_limit);
    if(best>0)printf("    Selected %.5g Mbps",best);
    nl();
    printf(" %s%s%s",ink(3),last,ink(0));nl();
    int h=height>=28?5:height>=24?4:3;
    plot_trace(&tx,h,1,"TX / 0.2s","Mbps");
    if (phase<0) plot_trace(&search_trace,h,3,"Search steps","Mbps");
    else plot_trace(&echo,h,2,"Echo RTT","ms");
    if(phase>=0) {
        table();
        printf(" %sP/F/? = pass/fail/check   Min replies 95%%   Times in ms%s",ink(4),ink(0));nl();
        printf(" %sLoss and jitter use After when available, otherwise Before.%s",ink(4),ink(0));nl();
    } else {
        printf(" %sUp to 3 trials per candidate. RTT starts with the load profile.%s",ink(4),ink(0));nl();
    }
    printf(" %s%s%s",ink(3),pause_test?"Change conditions, then press Enter to continue.":
          failed?"Measurement stopped. Check the log.":completed?"Finished.":replay?"Recorded samples, accelerated playback.":"Ctrl+C to stop. Graphs show recent samples.",ink(0));
    if (ansi) printf("\033[J");
    fflush(stdout);
}

int main(int argc,char **argv)
{
    if(argc!=3 || (strcmp(argv[1],"--follow") && strcmp(argv[1],"--replay") &&
                   strcmp(argv[1],"--snapshot"))) {
        fprintf(stderr,"Usage: qos-term --follow|--replay|--snapshot EVENTS.jsonl\n");
        return 2;
    }
    FILE *in=fopen(argv[2],"r");
    if(!in){perror(argv[2]);return 1;}
    replay=!strcmp(argv[1],"--replay");
    snapshot=!strcmp(argv[1],"--snapshot");
    ansi=!snapshot&&isatty(1)&&(!getenv("TERM")||strcmp(getenv("TERM"),"dumb"));
    color=ansi&&!getenv("NO_COLOR");
    if(ansi) printf("\033[2J");
    char *line=NULL;size_t sz=0;
    int pending=0, blanks=0;
    while(!completed&&!failed){
        long pos=ftell(in);
        ssize_t n=getline(&line,&sz,in);
        if(n<1 || line[n-1]!='\n'){
            if(ferror(in)){perror("read");failed=1;break;}
            if(snapshot||replay)break;
            if(fseek(in,pos,SEEK_SET)){perror("seek");failed=1;break;}
            if(ansi&&(pending||blanks++%25==0)) draw();
            pending=0;
            usleep(35000);
            continue;
        }
        cJSON *e=cJSON_Parse(line);
        if(!e){failed=1;break;}
        process(e);
        cJSON_Delete(e);
        pending++;
        if(replay&&ansi&&(pending>=3||completed)) {
            draw();pending=0;usleep(30000);
        }
    }
    draw();nl();
    free(line);fclose(in);
    return failed?1:0;
}
