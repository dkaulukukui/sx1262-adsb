#ifndef TECHO_BACKLOG_H
#define TECHO_BACKLOG_H
#include "receiver.h"

/* Captures waiting for the decoder, oldest first. When it is full, a new
 * capture that looks more like a reply than some waiting capture takes the
 * place of the least promising one, and still joins at the back, so the
 * decoder keeps seeing captures in arrival order. Slots never move: order[]
 * lists them. No locking here; the caller provides it. */
enum { BACKLOG_DEPTH = 32, SHAPE_UNKNOWN = 255 };
typedef struct {
    Capture slot[BACKLOG_DEPTH];
    uint8_t shape[BACKLOG_DEPTH];   /* ReplyShape per slot, or SHAPE_UNKNOWN. */
    uint8_t order[BACKLOG_DEPTH];   /* order[0] is the oldest waiting slot. */
    unsigned count;
} Backlog;
typedef ReplyShape (*Classify)(const Capture *capture);

void backlog_init(Backlog *b);
bool backlog_push(Backlog *b, const Capture *c, uint8_t shape);
bool backlog_pop(Backlog *b, Capture *out);
/* Position in order[] of the waiting capture to give up for one of shape
 * incoming, or -1 to keep them all. An unknown shape is classified, once. */
int backlog_victim(Backlog *b, ReplyShape incoming, Classify classify);
void backlog_replace(Backlog *b, int position, const Capture *c, uint8_t shape);
#endif
