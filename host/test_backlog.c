#include "backlog.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr,"line %d: %s\n",__LINE__,#expr); exit(1); } } while (0)

static Backlog b;
static unsigned classified;
/* Test captures carry their true shape in dial_hz. */
static ReplyShape classify(const Capture *c) { classified++; return (ReplyShape)c->dial_hz; }
static Capture capture(uint32_t block, ReplyShape shape) { return (Capture){.block=block,.dial_hz=shape}; }

static uint32_t pop(void) { Capture c; CHECK(backlog_pop(&b,&c)); return c.block; }

int main(void) {
    /* Strength: the deepest 80-sample average below the floor. */
    Capture s = {.floor=100};
    memset(s.raw,100,SAMPLES);
    CHECK(backlog_strength(&s)==0);
    for (int i=50; i<130; i++) s.raw[i]=60;        /* 80 samples 40 codes down */
    CHECK(backlog_strength(&s)==40);
    for (int i=130; i<170; i++) s.raw[i]=20;       /* a stronger half window */
    CHECK(backlog_strength(&s)==(40*40+80*40)/80); /* best window: 40 at 20, 40 at 60 */
    memset(s.raw,255,SAMPLES);
    CHECK(backlog_strength(&s)==0);                /* above the floor counts as none */
    s.floor=255; memset(s.raw,0,SAMPLES);
    CHECK(backlog_strength(&s)==255);

    /* Equal ranks come out oldest first; a full backlog refuses a push. */
    backlog_init(&b);
    for (uint32_t i=0; i<BACKLOG_DEPTH; i++) { Capture c=capture(i,LONG_REPLY); CHECK(backlog_push(&b,&c,LONG_REPLY,20)); }
    Capture c=capture(99,LONG_REPLY);
    CHECK(!backlog_push(&b,&c,LONG_REPLY,20));
    /* Nothing ranks below an equal newcomer; a stronger one evicts the oldest. */
    CHECK(backlog_victim(&b,LONG_REPLY,20,classify)==-1);
    CHECK(backlog_victim(&b,SHORT_REPLY,200,classify)==-1);  /* shape comes first */
    int victim=backlog_victim(&b,LONG_REPLY,21,classify);
    CHECK(victim==0);
    backlog_replace(&b,victim,&c,LONG_REPLY,21);
    CHECK(b.count==BACKLOG_DEPTH);
    /* The strongest goes first, then the rest in arrival order. */
    CHECK(pop()==99);
    for (uint32_t i=1; i<BACKLOG_DEPTH; i++) CHECK(pop()==i);
    CHECK(!backlog_pop(&b,&c) && b.count==0);

    /* Captures admitted unchecked go first in arrival order; then by rank. */
    backlog_init(&b);
    const ReplyShape unchecked[4]={SHORT_REPLY,NO_REPLY,NO_REPLY,LONG_REPLY};
    for (uint32_t i=0; i<4; i++) { c=capture(i,unchecked[i]); CHECK(backlog_push(&b,&c,SHAPE_UNKNOWN,30)); }
    c=capture(4,SHORT_REPLY); CHECK(backlog_push(&b,&c,SHORT_REPLY,90));
    c=capture(5,LONG_REPLY);  CHECK(backlog_push(&b,&c,LONG_REPLY,10));
    c=capture(6,LONG_REPLY);  CHECK(backlog_push(&b,&c,LONG_REPLY,50));
    c=capture(7,LONG_REPLY);  CHECK(backlog_push(&b,&c,LONG_REPLY,10));
    const uint32_t want[]={0,1,2,3,6,5,7,4};
    for (unsigned i=0; i<8; i++) CHECK(pop()==want[i]);

    /* Fill: unchecked captures are classified for eviction, once each. */
    backlog_init(&b);
    for (uint32_t i=0; i<4; i++) { c=capture(i,unchecked[i]); CHECK(backlog_push(&b,&c,SHAPE_UNKNOWN,30)); }
    for (uint32_t i=4; i<BACKLOG_DEPTH; i++) {
        ReplyShape shape=i%2 ? SHORT_REPLY : LONG_REPLY;
        c=capture(i,shape); CHECK(backlog_push(&b,&c,shape,(uint8_t)i));
    }
    classified=0;
    victim=backlog_victim(&b,LONG_REPLY,1,classify);   /* the oldest empty capture */
    CHECK(victim==1 && classified==4);
    c=capture(100,LONG_REPLY); backlog_replace(&b,victim,&c,LONG_REPLY,1);
    classified=0;
    CHECK(backlog_victim(&b,LONG_REPLY,1,classify)==1 && classified==0);   /* block 2 */
    c=capture(101,LONG_REPLY); backlog_replace(&b,1,&c,LONG_REPLY,1);
    /* Then the weakest short reply: block 5 (strength 5), not block 0 (30). */
    victim=backlog_victim(&b,LONG_REPLY,1,classify);
    CHECK(b.slot[b.order[victim]].block==5);
    /* A weak long reply cannot displace another long reply. */
    for (unsigned i=0; i<b.count; i++)
        if (b.shape[b.order[i]]==SHORT_REPLY) b.shape[b.order[i]]=LONG_REPLY;
    CHECK(backlog_victim(&b,LONG_REPLY,0,classify)==-1);

    /* A slot freed by a pop is reused. */
    backlog_init(&b);
    for (uint32_t i=0; i<3; i++) { c=capture(i,LONG_REPLY); CHECK(backlog_push(&b,&c,LONG_REPLY,5)); }
    CHECK(pop()==0);
    c=capture(3,LONG_REPLY); CHECK(backlog_push(&b,&c,LONG_REPLY,5));
    CHECK(pop()==1 && pop()==2 && pop()==3);
    puts("backlog: ok");
}
