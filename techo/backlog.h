#ifndef TECHO_BACKLOG_H
#define TECHO_BACKLOG_H
#include "receiver.h"

/* Captures waiting for the decoder. Each has a reply shape and a strength,
 * and ranks by shape first, then strength. The decoder takes the best-ranked
 * capture next, oldest first among equals. A capture admitted before its
 * shape was checked goes first, in arrival order: it arrived while the queue
 * was nearly empty. When the queue is full, a new capture takes the place of
 * the lowest-ranked one if it ranks above it. On the RAK4630 most strong
 * 112-bit captures never decode, and the ones that do are mostly the
 * strongest. Slots never move: order[] lists them, oldest first. No locking
 * here; the caller provides it. */
enum { BACKLOG_DEPTH = 32, SHAPE_UNKNOWN = 255 };
typedef struct {
    Capture slot[BACKLOG_DEPTH];
    uint8_t shape[BACKLOG_DEPTH];     /* ReplyShape per slot, or SHAPE_UNKNOWN. */
    uint8_t strength[BACKLOG_DEPTH];
    uint8_t order[BACKLOG_DEPTH];     /* order[0] is the oldest waiting slot. */
    unsigned count;
} Backlog;
typedef ReplyShape (*Classify)(const Capture *capture);

/* The strongest 60 us (80-sample) average below the capture's floor, in
 * half-dB codes, at most 255. */
uint8_t backlog_strength(const Capture *c);
void backlog_init(Backlog *b);
bool backlog_push(Backlog *b, const Capture *c, uint8_t shape, uint8_t strength);
bool backlog_pop(Backlog *b, Capture *out);
/* Position in order[] of the waiting capture to give up for one of this
 * shape and strength, or -1 to keep them all. An unknown shape is
 * classified, once. */
int backlog_victim(Backlog *b, ReplyShape shape, uint8_t strength, Classify classify);
void backlog_replace(Backlog *b, int position, const Capture *c, uint8_t shape, uint8_t strength);
#endif
