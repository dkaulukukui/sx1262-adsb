#include "backlog.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr,"line %d: %s\n",__LINE__,#expr); exit(1); } } while (0)

static Backlog b;
static unsigned classified;
/* Test captures carry their true shape in floor. */
static ReplyShape classify(const Capture *c) { classified++; return (ReplyShape)c->floor; }
static Capture capture(uint32_t block, ReplyShape shape) { return (Capture){.block=block,.floor=(uint8_t)shape}; }

static void drain(const uint32_t *want, unsigned n) {
    Capture c;
    for (unsigned i=0; i<n; i++) { CHECK(backlog_pop(&b,&c)); CHECK(c.block==want[i]); }
    CHECK(!backlog_pop(&b,&c) && b.count==0);
}

int main(void) {
    /* First in, first out, and refuse a plain push when full. */
    backlog_init(&b);
    for (uint32_t i=0; i<BACKLOG_DEPTH; i++) {
        Capture c=capture(i,LONG_REPLY);
        CHECK(backlog_push(&b,&c,LONG_REPLY));
    }
    Capture extra=capture(99,LONG_REPLY);
    CHECK(!backlog_push(&b,&extra,LONG_REPLY));
    /* Everything waiting is already a long reply: keep it all. */
    CHECK(backlog_victim(&b,LONG_REPLY,classify)==-1);
    uint32_t all[BACKLOG_DEPTH];
    for (unsigned i=0; i<BACKLOG_DEPTH; i++) all[i]=i;
    drain(all,BACKLOG_DEPTH);

    /* Fill with a mix. Blocks 0-3 were admitted unchecked, like the radio
     * task's first four; their true shapes are short, none, none, long. */
    backlog_init(&b);
    const ReplyShape unchecked[4]={SHORT_REPLY,NO_REPLY,NO_REPLY,LONG_REPLY};
    for (uint32_t i=0; i<4; i++) { Capture c=capture(i,unchecked[i]); CHECK(backlog_push(&b,&c,SHAPE_UNKNOWN)); }
    for (uint32_t i=4; i<BACKLOG_DEPTH; i++) {
        ReplyShape s=i%2 ? SHORT_REPLY : LONG_REPLY;
        Capture c=capture(i,s);
        CHECK(backlog_push(&b,&c,s));
    }
    /* A long reply displaces the oldest capture with no reply shape: block 1. */
    classified=0;
    int victim=backlog_victim(&b,LONG_REPLY,classify);
    CHECK(victim==1 && classified==4);
    Capture c=capture(100,LONG_REPLY);
    backlog_replace(&b,victim,&c,LONG_REPLY);
    /* Unknown shapes are classified only once. Next goes block 2. */
    classified=0;
    victim=backlog_victim(&b,LONG_REPLY,classify);
    CHECK(victim==1 && classified==0);
    c=capture(101,LONG_REPLY);
    backlog_replace(&b,victim,&c,LONG_REPLY);
    /* With no empty captures left, a long reply takes the oldest short one,
     * block 0; a short reply finds nothing weaker than itself. */
    CHECK(backlog_victim(&b,SHORT_REPLY,classify)==-1);
    CHECK(backlog_victim(&b,NO_REPLY,classify)==-1);
    victim=backlog_victim(&b,LONG_REPLY,classify);
    CHECK(victim==0);
    c=capture(102,LONG_REPLY);
    backlog_replace(&b,victim,&c,LONG_REPLY);
    CHECK(b.count==BACKLOG_DEPTH);
    /* Survivors keep their arrival order and the newcomers follow. */
    uint32_t want[BACKLOG_DEPTH], n=0;
    want[n++]=3;
    for (uint32_t i=4; i<BACKLOG_DEPTH; i++) want[n++]=i;
    want[n++]=100; want[n++]=101; want[n++]=102;
    CHECK(n==BACKLOG_DEPTH);
    drain(want,n);

    /* A slot freed by a pop is reused, and order stays first in, first out. */
    backlog_init(&b);
    for (uint32_t i=0; i<3; i++) { c=capture(i,LONG_REPLY); CHECK(backlog_push(&b,&c,LONG_REPLY)); }
    CHECK(backlog_pop(&b,&c) && c.block==0);
    c=capture(3,LONG_REPLY); CHECK(backlog_push(&b,&c,LONG_REPLY));
    const uint32_t rest[]={1,2,3};
    drain(rest,3);
    puts("backlog: ok");
}
