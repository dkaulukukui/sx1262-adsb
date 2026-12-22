#include "backlog.h"
#include <string.h>

uint8_t backlog_strength(const Capture *c) {
    enum { WINDOW = 80 };
    int sum = 0;
    for (int i = 0; i < WINDOW; i++) sum += c->raw[i];
    int least = sum;
    for (int i = WINDOW; i < SAMPLES; i++) {
        sum += c->raw[i] - c->raw[i-WINDOW];
        if (sum < least) least = sum;
    }
    int rise = (c->floor*WINDOW - least) / WINDOW;
    return (uint8_t)(rise < 0 ? 0 : rise > 255 ? 255 : rise);
}

void backlog_init(Backlog *b) {
    b->count = 0;
    for (unsigned i = 0; i < BACKLOG_DEPTH; i++) b->order[i] = (uint8_t)i;
}

static unsigned rank(const Backlog *b, uint8_t s) {
    return (unsigned)b->shape[s] << 8 | b->strength[s];
}

static void take(Backlog *b, unsigned position) {
    uint8_t s = b->order[position];
    memmove(b->order+position, b->order+position+1, BACKLOG_DEPTH-1-position);
    b->order[BACKLOG_DEPTH-1] = s;
    b->count--;
}

/* order[count..] holds the free slots. */
bool backlog_push(Backlog *b, const Capture *c, uint8_t shape, uint8_t strength) {
    if (b->count == BACKLOG_DEPTH) return false;
    uint8_t s = b->order[b->count++];
    b->slot[s] = *c;
    b->shape[s] = shape;
    b->strength[s] = strength;
    return true;
}

bool backlog_pop(Backlog *b, Capture *out) {
    if (!b->count) return false;
    unsigned best = 0;
    for (unsigned i = 0; i < b->count; i++) {
        uint8_t s = b->order[i];
        if (b->shape[s] == SHAPE_UNKNOWN) { best = i; break; }
        if (rank(b,s) > rank(b,b->order[best])) best = i;
    }
    *out = b->slot[b->order[best]];
    take(b,best);
    return true;
}

/* Give up the lowest rank first and, among equals, the oldest. */
int backlog_victim(Backlog *b, ReplyShape shape, uint8_t strength, Classify classify) {
    unsigned incoming = (unsigned)shape << 8 | strength;
    int best = -1;
    for (unsigned i = 0; i < b->count; i++) {
        uint8_t s = b->order[i];
        if (b->shape[s] == SHAPE_UNKNOWN) b->shape[s] = (uint8_t)classify(&b->slot[s]);
        if (rank(b,s) >= incoming) continue;
        if (best < 0 || rank(b,s) < rank(b,b->order[best])) best = (int)i;
    }
    return best;
}

void backlog_replace(Backlog *b, int position, const Capture *c, uint8_t shape, uint8_t strength) {
    /* The freed slot joins the free list, and the newcomer joins the back. */
    take(b,(unsigned)position);
    backlog_push(b,c,shape,strength);
}
