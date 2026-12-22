/* The Nordic has one core. Give radio polling first choice of CPU and keep
 * e-paper refreshes and trellis searches in their own preemptible tasks. */
#include "board.h"
#include "radio.h"
#include "sleep.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "nrf.h"
#include "backlog.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* A headless build has no screen and no wake button. USB then carries the
 * radio state and every result, as on the T3-S3, and the receiver stays
 * awake until sleep is requested over USB. */
#ifndef HEADLESS
#define HEADLESS 0
#endif

/* Four unchecked captures preserve background samples. The remaining slots
 * can absorb a group of replies while the single core finishes a hard one.
 * Waiting captures rank by reply shape, then strength: the decoder takes the
 * best one next, and once the queue is full a better capture displaces the
 * worst. */
enum { QUEUE_DEPTH=BACKLOG_DEPTH, UNCHECKED=4 };
/* The radio triggers when a 60 us average rises this many half-dB codes
 * above the calibrated floor. Every reply decoded on the RAK4630 cleared
 * 11 dB. 6 dB skips about 60% of the background bursts that 2.5 dB let in. */
enum { TRIGGER_DEFAULT=12, TRIGGER_MIN=5, TRIGGER_MAX=40 };
/* Advances only when both the fresh queue and the deferred passes are idle. */
static atomic_uint idle_polls;
static QueueHandle_t results, pages;
/* The radio task adds to the backlog and the decoder task takes from it.
 * The radio task has the higher priority on this single core, so the decoder
 * never runs while it chooses a capture to evict. A pop still happens inside
 * a critical section, and the semaphore counts waiting captures. */
static Backlog backlog;
static SemaphoreHandle_t waiting;
static atomic_uint requested=DEFAULT_HZ, applied, failed, bursts, polls, retries, dropped;
static atomic_uint filtered, deferred, evicted, trigger=TRIGGER_DEFAULT;
/* Decoder task: captures taken from the backlog and the milliseconds their
 * first pass took. A pass shorter than a tick still counts when it spans one,
 * so the average holds over many captures. */
static atomic_uint decoded_captures, first_pass_ms;
static atomic_bool bench_requested;

/* The nRF52840 leaves its flash cache off after reset. Every instruction
 * and every model table the decoder reads sits in flash. */
static void flash_cache(bool on) {
    NRF_NVMC->ICACHECNF=on ? NVMC_ICACHECNF_CACHEEN_Msk : 0;
}

/* Decoder task only, since the self-test shares the decoder's workspace:
 * time the built-in DF17 decode with the flash cache off and on, then once
 * more with task switching suspended. The CPU cycle counter times that run,
 * so the difference shows how much of the core the other tasks take. */
static void bench_decoder(void) {
    unsigned tenths[2];
    for (int on=0; on<2; on++) {
        flash_cache(on);
        int64_t start=uptime_ms();
        for (int i=0; i<10; i++) decoder_self_test();
        tenths[on]=(unsigned)(uptime_ms()-start);
    }
    flash_cache(true);
    CoreDebug->DEMCR|=CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL|=DWT_CTRL_CYCCNTENA_Msk;
    vTaskSuspendAll();
    uint32_t start=DWT->CYCCNT;
    decoder_self_test();
    uint32_t cycles=DWT->CYCCNT-start;
    xTaskResumeAll();
    unsigned alone=(unsigned)((cycles+SystemCoreClock/20000)/(SystemCoreClock/10000));
    char msg[128];
    snprintf(msg,sizeof(msg),"SXBENCH self_test_ms cache_off=%u.%u cache_on=%u.%u alone=%u.%u\n",
             tenths[0]/10,tenths[0]%10,tenths[1]/10,tenths[1]%10,alone/10,alone%10);
    board_print(msg);
}
static unsigned armed_trigger;   /* Radio task: the margin of the current threshold. */
static atomic_int radio_error, decoder_ok;
static atomic_bool ready, watching, painted;
static Scope scope;
static uint32_t boot, saved=DEFAULT_HZ;
static bool mounted, trace_ok=true;
/* Field task: stream accepted replies as AVR lines and mute other output. */
static bool avr;
static Menu menu;
static const char *notice;
static unsigned test_count, cleaning;
static bool redraw;
static int64_t cleared=-1;
static Battery battery={.level=BATTERY_UNKNOWN};
static SleepControl sleep_control;
static bool ignore_button, ignore_pad;
typedef struct { Screen rows; CardView card; bool graph; ScopeView scope; unsigned cleaning; int battery; } Page;

/* Arm a short RAM recording over USB for the conducted test. Only the radio
 * task writes these entries. Publish each completed entry with release/acquire
 * so a dump can also read a partial run. Never print USB data in that task. */
enum { TRACE_SLOTS = 18 };
typedef enum { QUEUED, FILTERED, FULL } Admission;
typedef struct { Capture capture; Admission admission; } BenchTrace;
static BenchTrace *bench;
static atomic_uint bench_count;
static atomic_bool bench_armed;

static void bench_record(const Capture *c, Admission admission) {
    if (!atomic_load(&bench_armed)) return;
    unsigned n=atomic_load(&bench_count);
    if (n>=TRACE_SLOTS) return;
    bench[n].capture=*c;
    bench[n].admission=admission;
    atomic_store(&bench_count,n+1);
}

static void bench_dump(void) {
    static const char *const outcome[]={"queued","filtered","full"};
    static const char hex[]="0123456789abcdef";
    unsigned count=atomic_load(&bench_count);
    for (unsigned i=0; i<count; i++) {
        const Capture *c=&bench[i].capture;
        char line[620], first[22], last[22];
        int used=snprintf(line,sizeof(line),"SXTRACE %u %s %s %u %s ",
            (unsigned)c->block,receiver_decimal(c->first_ms,first),receiver_decimal(c->last_ms,last),
            c->floor,outcome[bench[i].admission]);
        for (int j=0;j<SAMPLES;j++) {
            line[used++]=hex[c->raw[j]>>4];
            line[used++]=hex[c->raw[j]&15];
        }
        line[used++]='\n'; line[used]=0;
        board_print(line);
    }
    board_print("SXEND\n");
}

static int arm(Capture *c) {
    uint32_t hz=atomic_load(&requested);
    if (hz!=c->dial_hz) {
        int err=radio_tune(hz);
        if (err) {
            atomic_store(&failed,hz);
            if (!c->dial_hz) return err;
            atomic_compare_exchange_strong(&requested,&hz,c->dial_hz);
            if ((err=radio_tune(c->dial_hz))) return err;
        } else c->dial_hz=hz;
    }
    int err=radio_calibrate(&c->floor,&c->threshold);
    armed_trigger=atomic_load(&trigger);
    c->threshold=c->floor>armed_trigger ? c->floor-armed_trigger : 1;
    if (!err) err=radio_arm(c->threshold);
    if (!err) atomic_store(&applied,c->dial_hz);
    return err;
}

static bool queue_capture(const Capture *c, uint8_t shape) {
    uint8_t strength=backlog_strength(c);
    taskENTER_CRITICAL();
    bool added=backlog_push(&backlog,c,shape,strength);
    taskEXIT_CRITICAL();
    if (added) { xSemaphoreGive(waiting); return true; }
    if (shape==SHAPE_UNKNOWN) return false;
    int victim=backlog_victim(&backlog,(ReplyShape)shape,strength,decoder_candidate);
    if (victim<0) return false;
    taskENTER_CRITICAL();
    backlog_replace(&backlog,victim,c,shape,strength);
    taskEXIT_CRITICAL();
    atomic_fetch_add(&evicted,1);
    return true;
}

static bool next_capture(Capture *c, TickType_t wait) {
    if (!xSemaphoreTake(waiting,wait)) return false;
    taskENTER_CRITICAL();
    bool ok=backlog_pop(&backlog,c);
    taskEXIT_CRITICAL();
    return ok;
}

static void timed_capture(const Capture *c) {
    int64_t start=uptime_ms();
    decoder_capture(c);
    atomic_fetch_add(&first_pass_ms,(unsigned)(uptime_ms()-start));
    atomic_fetch_add(&decoded_captures,1);
}

static int receive(void) {
    Capture c={.dial_hz=DEFAULT_HZ};
    int err=radio_start(false);
    if (err || (err=arm(&c))) return err;
    atomic_store(&ready,true);
    int64_t last=uptime_ms(), calibrated=last;
    for (;;) {
        vTaskDelay(1);
        bool stopping=atomic_load(&sleep_control.phase)==STOP_RADIO;
        uint8_t state;
        if ((err=radio_state(&state))) return err;
        atomic_fetch_add(&polls,1);
        int64_t now=uptime_ms();
        if (state==SCAN_COMPLETE) {
            c.first_ms=last; c.last_ms=now;
            if ((err=radio_read(c.raw))) return err;
            c.block=atomic_fetch_add(&bursts,1)+1;
        } else if (state!=SCAN_ARMED) return 0x103;
        if (atomic_load(&watching)) {
            uint8_t level;
            if ((err=radio_rssi(&level))) return err;
            taskENTER_CRITICAL();
            scope_sample(&scope,c.dial_hz,now,level,state==SCAN_COMPLETE?&c:NULL);
            taskEXIT_CRITICAL();
        }
        bool recalibrate=c.dial_hz!=atomic_load(&requested) || now-calibrated>=60000 ||
                         armed_trigger!=atomic_load(&trigger);
        /* On an ordinary capture the radio can start listening again while
         * we decide what goes in the queue. On a retune, queue the old
         * capture before arm() overwrites its frequency and noise floor. */
        if (state==SCAN_COMPLETE && !recalibrate && !stopping && (err=radio_arm(c.threshold))) return err;
        last=uptime_ms();
        if (state==SCAN_COMPLETE) {
            unsigned queued=backlog.count;
            ReplyShape needed=queued<QUEUE_DEPTH/2 ? SHORT_REPLY : LONG_REPLY;
            bool checked=queued>=UNCHECKED && atomic_load(&decoder_ok)>0;
            uint8_t shape=checked ? (uint8_t)decoder_candidate(&c) : SHAPE_UNKNOWN;
            Admission admission=QUEUED;
            if (checked && shape<needed) {
                admission=FILTERED;
                atomic_fetch_add(&filtered,1);
            } else if (!queue_capture(&c,shape)) {
                admission=FULL;
                atomic_fetch_add(&dropped,1);
            }
            bench_record(&c,admission);
        }
        if (stopping) return 0;  /* Hand off the last completed waveform before stopping. */
        if (recalibrate) {
            if (state==SCAN_ARMED && (err=radio_finish())) return err;
            if ((err=arm(&c))) return err;
            last=calibrated=uptime_ms();
        }
    }
}

static void radio_task(void *arg) {
    (void)arg;
    for (;;) {
        if (atomic_load(&sleep_control.phase)==STOP_RADIO) {
            int err=radio_sleep();
            if (err) atomic_store(&radio_error,err);
            atomic_store(&ready,false);
            sleep_radio_stopped(&sleep_control,uptime_ms());
            while (atomic_load(&sleep_control.phase)!=LISTENING) vTaskDelay(1);
        }
        int err=radio_bus_init();
        if (!err) err=radio_self_test();
        if (!err) err=receive();
        if (atomic_load(&sleep_control.phase)==STOP_RADIO) continue;
        atomic_store(&ready,false); atomic_store(&radio_error,err);
        atomic_fetch_add(&retries,1);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void publish(const Result *r) {
    static int64_t last_power=-30000;
    if (!r->length && r->capture.last_ms-last_power<30000) return;
    if (!r->length) last_power=r->capture.last_ms;
    xQueueSend(results,r,r->length?portMAX_DELAY:0);
}
static void decoder_task(void *arg) {
    (void)arg;
    bool ok=decoder_init(publish) && decoder_self_test();
    atomic_store(&decoder_ok,ok?1:-1);
    Capture c;
    for (;;) {
        /* Once the producer is stopped, this pass can safely certify that
         * neither queue has work left. Check before looking at either one. */
        bool stopped=atomic_load(&sleep_control.phase)==RADIO_STOPPED;
        int64_t now=uptime_ms();
        if (ok && atomic_exchange(&bench_requested,false)) bench_decoder();
        if (!ok) {
            if (stopped) sleep_decoder_idle(&sleep_control,now);
            vTaskDelay(pdMS_TO_TICKS(100));
        } else if (next_capture(&c,0)) timed_capture(&c);
        else if (!decoder_idle(now)) {
            if (stopped) sleep_decoder_idle(&sleep_control,now);
            atomic_fetch_add(&idle_polls,1);
            if (next_capture(&c,pdMS_TO_TICKS(10))) timed_capture(&c);
        }
        atomic_store(&deferred,decoder_evictions());
    }
}

static void display_task(void *arg) {
    (void)arg;
    Page page;
    unsigned cleaned=0;
    TickType_t wait=portMAX_DELAY;
    for (;;) {
        /* On timeout the old page is still here. A failed BUSY handshake
         * invalidates the panel shadow and the next attempt starts clean. */
        xQueueReceive(pages,&page,wait);
        if (page.card==SLEEP_CARD) {
            /* This task owns the glass. Finish the last waveform before
             * cutting power. A disconnected panel must not drain the cell. */
            bool ok=board_sleep_picture();
            if (!ok) ok=board_sleep_picture();
            board_print(ok?"SXSLEEP paper=1\n":"SXSLEEP paper=0\n");
            board_sleep();
        }
        bool ok=board_paint(page.rows,page.card,page.graph?&page.scope:NULL,page.battery,page.cleaning!=cleaned);
        if (ok) cleaned=page.cleaning;
        atomic_store(&painted,ok);
        wait=ok?portMAX_DELAY:pdMS_TO_TICKS(2500);
    }
}

static void key(Key k) {
    if (k==KEY_NONE) return;
    redraw=true;
    if (!menu.open) {
        if (k==KEY_TAP) history_older();
        else if (k==KEY_HOLD) history_live();
        else if (k==KEY_DOUBLE) {
            menu_open(&menu,atomic_load(&requested),SLEEP_NOW); notice=NULL;
            taskENTER_CRITICAL(); memset(&scope,0,sizeof(scope)); taskEXIT_CRITICAL();
            atomic_store(&watching,true);
        }
        return;
    }
    if (k==KEY_REPEAT && menu.action!=TUNE_UP && menu.action!=TUNE_DOWN) return;
    notice=NULL;
    if (k==KEY_TAP) { menu_next(&menu); return; }
    if (k==KEY_DOUBLE) {
        if (!atomic_load(&ready) || atomic_load(&applied)!=menu.hz) { notice="Tuning..."; return; }
        if (saved!=menu.hz && (!mounted || !journal_dial(menu.hz))) { notice="Save failed"; return; }
        saved=menu.hz;
    } else if (menu.action==SLEEP_NOW) {
        sleep_control.manual=true;
    } else if (menu.action==CLEAR_HISTORY) {
        int64_t cutoff=uptime_ms();
        if (!mounted || !journal_clear()) { notice="Erase failed"; return; }
        history_clear(); cleared=cutoff; test_count=0; notice="History cleared"; return;
    } else if (menu.action==DISCARD) {
        atomic_store(&requested,saved);
    } else {
        menu_adjust(&menu); atomic_store(&failed,0); atomic_store(&requested,menu.hz); return;
    }
    menu.open=false; atomic_store(&watching,false);
}

static void print_status(void) {
    char msg[512];
    unsigned margin=atomic_load(&trigger);
    unsigned passes=atomic_load(&decoded_captures), spent=atomic_load(&first_pass_ms);
    unsigned tenths=passes ? (unsigned)((10ull*spent+passes/2)/passes) : 0;
    snprintf(msg,sizeof(msg),"SXSTATUS %08"PRIx32" ready=%d selftest=%d bursts=%u polls=%u queue_full=%u evicted=%u filtered=%u deferred_drops=%u idle_polls=%u retries=%u error=%d log=%d oled=%d dial=%u saved=%u menu=%d heap=%d usb=%d adc_mv=%u quiet_s=%lu stream=%s trigger_db=%u.%u capture_ms=%u.%u first_pass_s=%u\n",
        boot,(int)atomic_load(&ready),atomic_load(&decoder_ok),atomic_load(&bursts),
        atomic_load(&polls),atomic_load(&dropped),atomic_load(&evicted),atomic_load(&filtered),atomic_load(&deferred),atomic_load(&idle_polls),
        atomic_load(&retries),atomic_load(&radio_error),
        mounted && trace_ok,(int)atomic_load(&painted),atomic_load(&applied),(unsigned)saved,menu.open,board_free_heap(),
        battery.level==BATTERY_USB,battery.mv,(unsigned long)((uptime_ms()-sleep_control.last_packet)/1000),
        avr?"avr":"sx",margin/2,margin%2*5,tenths/10,tenths%10,spent/1000);
    board_print(msg);
}

static void console(const Page *last_page) {
    static char line[48];
    static unsigned used;
    for (int ch;(ch=board_getchar())>=0;) {
        if (ch!='\r' && ch!='\n') { if (used<sizeof(line)-1) line[used++]=(char)ch; continue; }
        if (!used) continue;
        line[used]=0; used=0;
        if (!strcmp(line,"status")) print_status();
        else if (!strcmp(line,"trace arm")) {
            /* Reserve the few kilobytes only for a requested bench run.
             * The radio task is always higher priority on this single core. */
            if (!bench) bench=malloc(TRACE_SLOTS*sizeof(*bench));
            if (bench) {
                taskENTER_CRITICAL();
                atomic_store(&bench_count,0);
                atomic_store(&bench_armed,true);
                taskEXIT_CRITICAL();
                board_print("SXARMED 18\n");
            } else board_print("SXERROR out of trace memory\n");
        } else if (!strcmp(line,"trace dump")) {
            atomic_store(&bench_armed,false);
            bench_dump();
            atomic_store(&bench_count,0);
            free(bench);
            bench=NULL;
        } else if (!strcmp(line,"dump")) { board_print(mounted && journal_dump() ? "SXEND\n" : "SXERROR reading journal\n"); }
        else if (!strcmp(line,"stream") || !strcmp(line,"stream avr") || !strcmp(line,"stream sx")) {
            if (line[6]) {
                avr=!strcmp(line+7,"avr");
                if (!mounted || !journal_stream(avr)) board_print("SXERROR stream mode not saved\n");
            }
            board_print(avr?"SXSTREAM avr\n":"SXSTREAM sx\n");
        }
        else if (!strcmp(line,"bench")) atomic_store(&bench_requested,true);
        else if (!strcmp(line,"trigger") || !strncmp(line,"trigger ",8)) {
            if (line[7]) {
                /* Decibels with at most one decimal, in half-dB steps: 6 or 4.5. */
                char *end;
                unsigned long whole=strtoul(line+8,&end,10), half=0;
                if (*end=='.' && end[1]>='0' && end[1]<='9' && !end[2]) { half=end[1]>='5'; end+=2; }
                unsigned long codes=whole*2+half;
                if (end==line+8 || *end || codes<TRIGGER_MIN || codes>TRIGGER_MAX) {
                    board_print("SXERROR trigger takes 2.5 to 20 dB\n");
                    continue;
                }
                atomic_store(&trigger,(unsigned)codes);
                if (!mounted || !journal_trigger((uint8_t)codes)) board_print("SXERROR trigger not saved\n");
            }
            char msg[32];
            unsigned margin=atomic_load(&trigger);
            snprintf(msg,sizeof(msg),"SXTRIGGER %u.%u\n",margin/2,margin%2*5);
            board_print(msg);
        }
        else if (!strcmp(line,"paper")) board_paper_status();
        else if (!strcmp(line,"paper clean")) { cleaning++; redraw=true; }
        else if (!strcmp(line,"bootloader")) board_bootloader();
        else if (!strcmp(line,"screen")) {
            for (int i=0;i<LINES;i++) {
                board_print("SXROW "); board_print(last_page->rows[i]); board_print("\n");
            }
            board_print("SXEND\n");
        } else if (!strncmp(line,"tune ",5)) {
            char *end;
            unsigned long hz=strtoul(line+5,&end,10);
            if (!menu.open && !*end && hz>=MIN_HZ && hz<=MAX_HZ)
                atomic_store(&requested,(uint32_t)hz); /* USB bench setting lasts until reset. */
        } else if (!strcmp(line,"key double")) key(KEY_DOUBLE);
        else if (!strcmp(line,"key tap")) key(KEY_TAP);
        else if (!strcmp(line,"key hold")) key(KEY_HOLD);
        else if (!strcmp(line,"key pad") && menu.open) key(KEY_HOLD);
    }
}

#if HEADLESS
#include "radio_bus.h"

static int64_t flash_until;

static const char *radio_error_name(int err) {
    static char code[12];
    switch (err) {  /* The T3-S3 reports the same codes by their ESP-IDF names. */
    case RADIO_BAD_STATE: return "ESP_ERR_INVALID_STATE";
    case RADIO_TIMEOUT: return "ESP_ERR_TIMEOUT";
    case RADIO_BAD_RESPONSE: return "ESP_ERR_INVALID_RESPONSE";
    }
    snprintf(code,sizeof(code),"0x%x",err);
    return code;
}

static void report_result(const Result *r) {
    static char line[1450];
    char head[48], ms[22];
    int64_t now=uptime_ms();
    if (r->length && !r->evidence_index) flash_until=now+100;
    if (avr) return;
    observation(line,sizeof(line),r,boot,now,test_count,atomic_load(&deferred));
    snprintf(head,sizeof(head),"%s %s ",r->evidence_index?"SXSUPPORT":"SXOBS",receiver_decimal(now,ms));
    board_print(head); board_print(line); board_print("\n");
    if (r->length==7 && !r->evidence_index) {
        int used=snprintf(line,sizeof(line),"SXDF11 %08"PRIx32" %s ",boot,receiver_decimal(r->capture.last_ms,ms));
        for (int i=0;i<7;i++) used+=snprintf(line+used,sizeof(line)-used,"%02x",r->word[i]);
        snprintf(line+used,sizeof(line)-used," %u\n",r->evidence_count);
        board_print(line);
    }
}

/* Prints made before a terminal opens are lost. On opening, repeat the
 * radio state and status line. Afterwards print changes and a status line
 * every minute. An AVR stream carries none of these, only the LEDs move. */
static void report_state(int64_t now) {
    static bool was_ready, was_open;
    static unsigned seen_retries;
    static int64_t last_status;
    bool open=board_console_open(), is_ready=atomic_load(&ready);
    unsigned tries=atomic_load(&retries);
    char msg[64];
    if (open && !was_open) {
        was_ready=false;
        if (tries) seen_retries=tries-1;
        last_status=now-60000;
    }
    if (tries!=seen_retries && !is_ready && !avr) {
        snprintf(msg,sizeof(msg),"SXERROR radio %s\n",radio_error_name(atomic_load(&radio_error)));
        board_print(msg);
    }
    if (is_ready && !was_ready && !avr) {
        snprintf(msg,sizeof(msg),"SXREADY %08"PRIx32"\n",boot);
        board_print(msg);
    }
    if (now-last_status>=60000) { if (!avr) print_status(); last_status=now; }
    was_open=open; was_ready=is_ready; seen_retries=tries;
    board_leds(is_ready,now<flash_until);
}
#endif

static void field_task(void *arg) {
    (void)arg;
    static Page page, previous;
    static Scope snapshot;
    Button button={0}, pad={0};
    bool allow_clean=false;
    int64_t drawn=-1000;
    for (;;) {
        Result r;
        if (xQueueReceive(results,&r,pdMS_TO_TICKS(10)) && r.capture.last_ms>cleared) {
            sleep_received(&sleep_control,&r);
            if (r.length && !r.evidence_index) {
                Card c={.boot=boot,.ms=r.capture.last_ms,.length=r.length};
                memcpy(c.word,r.word,r.length);
                if ((r.word[0]>>3)==2) c.test_count=++test_count;
                history_add(c); redraw=true;
            }
            if (avr) {
                char line[32];
                if (avr_line(line,sizeof(line),&r)) board_print(line);
            }
#if HEADLESS
            report_result(&r);
#endif
            if (mounted) trace_ok=journal_save(&r,boot,test_count);
        }
        int64_t now=uptime_ms();
        bool pressed=board_button(), touched=board_touch();
        if (!pressed) ignore_button=false;
        if (!touched) ignore_pad=false;
        bool was_down=button.down;
        Key event=button_update(&button,pressed && !ignore_button,now);
        bool pad_down=pad.down;
        button_update(&pad,touched && !ignore_pad,now);
        if (!was_down && button.down) allow_clean=!menu.open;
        /* Fire once on a debounced pad press. Holding a finger there must
         * never apply the same setting twice. A pad press in LIVE is idle. */
        if (menu.open && pad.down && !pad_down) key(KEY_HOLD);
        key(event);
        /* Holding still returns to LIVE after 0.8 s. Keep holding for three
         * seconds to wash out a ghost image without restarting the receiver. */
        if (allow_clean && button.down && button.held && now-button.pressed>=3000) {
            cleaning++; redraw=true; allow_clean=false;
        }
        console(&previous);
#if HEADLESS
        report_state(now);
#endif
        bool drained=atomic_load(&sleep_control.phase)==DECODER_DRAINED && !uxQueueMessagesWaiting(results);
        if (sleep_due(&sleep_control,now,drained)) {
            page.card=SLEEP_CARD;
            xQueueOverwrite(pages,&page);
            vTaskSuspend(NULL);  /* Journal closed. The display task finishes shutdown. */
        }
        if (!redraw && now-drawn<1000) continue;
        redraw=false;
        drawn=now;
        memset(&page,0,sizeof(page));
        page.cleaning=cleaning;
        board_read_battery(&battery,now);
        page.battery=battery.level;
        if (menu.open) {
            if (atomic_load(&failed)==menu.hz) {
                menu.hz=atomic_load(&requested); notice="PLL did not lock";
            }
            taskENTER_CRITICAL(); snapshot=scope; taskEXIT_CRITICAL();
            scope_view(&snapshot,menu.hz,now,&page.scope);
            menu_screen(&menu,&page.scope,menu.hz!=atomic_load(&applied)?"Tuning...":notice,true,page.rows);
            page.graph=true;
        } else {
            page.card=history_screen(page.rows,boot,now);
            const char *problem=NULL;
            if (!atomic_load(&ready)) problem=atomic_load(&retries)?"Radio retry":"Starting radio";
            if (!mounted || !trace_ok) problem="Log unavailable";
            if (atomic_load(&decoder_ok)<0) problem="Decoder failed";
            if (problem) strcpy(page.rows[7],problem);
        }
        if (memcmp(&previous,&page,sizeof(page))) {
            xQueueOverwrite(pages,&page); previous=page;
        }
    }
}

void techo_start(void) {
    flash_cache(true);
    /* A wake press belongs to the previous screen. Ignore that input until
     * release, but let the user work the other control immediately. */
    ignore_button=board_button();
    ignore_pad=board_touch();
    sleep_control.last_packet=uptime_ms();
    sleep_control.stay_awake=HEADLESS;
    boot=board_random(); history_set_boot(boot);
    uint8_t margin=TRIGGER_DEFAULT;
    mounted=journal_begin(&saved,&avr,&margin); atomic_store(&requested,saved);
    if (margin>=TRIGGER_MIN && margin<=TRIGGER_MAX) atomic_store(&trigger,margin);
    backlog_init(&backlog);
    waiting=xSemaphoreCreateCounting(QUEUE_DEPTH,0);
    results=xQueueCreate(6,sizeof(Result));
    pages=xQueueCreate(1,sizeof(Page));
    if (!waiting || !results || !pages ||
        xTaskCreate(display_task,"paper",1100,NULL,1,NULL)!=pdPASS ||
        xTaskCreate(field_task,"field",2000,NULL,2,NULL)!=pdPASS ||
        xTaskCreate(decoder_task,"decode",4500,NULL,1,NULL)!=pdPASS ||
        xTaskCreate(radio_task,"radio",1100,NULL,3,NULL)!=pdPASS) {
        for (;;) { board_print("SXERROR task memory\n"); vTaskDelay(pdMS_TO_TICKS(1000)); }
    }
}
