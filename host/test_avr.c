#include "receiver.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr,"line %d: %s\n",__LINE__,#expr); exit(1); } } while (0)

int main(void) {
    char line[32];
    /* A DF17 airborne position received by the RAK4630 on 2026-12-21. */
    Result r={.length=14};
    const uint8_t df17[14]={0x8d,0xaa,0xf0,0xc3,0x58,0x2d,0x12,0x3a,0x77,0xc7,0xbd,0xd8,0x0a,0x42};
    memcpy(r.word,df17,sizeof(df17));
    CHECK(avr_line(line,sizeof(line),&r)==31);
    CHECK(!strcmp(line,"*8DAAF0C3582D123A77C7BDD80A42;\n"));

    /* A short all-call reply: 7 bytes, 16 characters plus the newline. */
    Result s={.length=7};
    const uint8_t df11[7]={0x5d,0xaa,0xf0,0xc3,0x12,0x34,0x56};
    memcpy(s.word,df11,sizeof(df11));
    CHECK(avr_line(line,sizeof(line),&s)==17);
    CHECK(!strcmp(line,"*5DAAF0C3123456;\n"));
    CHECK(avr_line(line,18,&s)==17);     /* Exactly enough room, with the NUL. */
    CHECK(avr_line(line,17,&s)==0);

    /* A support trace repeats a word already reported. */
    s.evidence_index=2;
    CHECK(avr_line(line,sizeof(line),&s)==0);

    /* Bench TEST words are private and not Mode S. */
    Result t={.length=14};
    t.word[0]=2<<3; memcpy(t.word+1,"TEST",4);
    CHECK(avr_line(line,sizeof(line),&t)==0);

    /* Power recordings carry no word. */
    Result p={0};
    CHECK(avr_line(line,sizeof(line),&p)==0);

    /* A long reply needs 32 bytes with the NUL. */
    CHECK(avr_line(line,32,&r)==31);
    CHECK(avr_line(line,31,&r)==0);
    puts("avr: ok");
}
