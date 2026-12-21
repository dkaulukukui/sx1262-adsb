#include "backlog.h"
#include <string.h>

void backlog_init(Backlog *b) {
    b->count=0;
    for (unsigned i=0; i<BACKLOG_DEPTH; i++) b->order[i]=(uint8_t)i;
}

/* order[count..] holds the free slots. */
bool backlog_push(Backlog *b, const Capture *c, uint8_t shape) {
    if (b->count==BACKLOG_DEPTH) return false;
    uint8_t s=b->order[b->count++];
    b->slot[s]=*c;
    b->shape[s]=shape;
    return true;
}

bool backlog_pop(Backlog *b, Capture *out) {
    if (!b->count) return false;
    uint8_t s=b->order[0];
    *out=b->slot[s];
    memmove(b->order,b->order+1,BACKLOG_DEPTH-1);
    b->order[BACKLOG_DEPTH-1]=s;
    b->count--;
    return true;
}

/* Give up the weakest shape first and, among equals, the oldest: it has
 * waited longest and its neighbours in time are the likeliest to be gone. */
int backlog_victim(Backlog *b, ReplyShape incoming, Classify classify) {
    int best=-1;
    for (unsigned i=0; i<b->count; i++) {
        uint8_t s=b->order[i];
        if (b->shape[s]==SHAPE_UNKNOWN) b->shape[s]=(uint8_t)classify(&b->slot[s]);
        if (b->shape[s]>=incoming) continue;
        if (best<0 || b->shape[s]<b->shape[b->order[best]]) best=(int)i;
    }
    return best;
}

void backlog_replace(Backlog *b, int position, const Capture *c, uint8_t shape) {
    uint8_t s=b->order[position];
    memmove(b->order+position,b->order+position+1,b->count-1-position);
    b->order[b->count-1]=s;
    b->slot[s]=*c;
    b->shape[s]=shape;
}
