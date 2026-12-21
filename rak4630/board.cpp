/* RAK4630 WisBlock core on a RAK19003 Mini base board. The base has no
 * display and no user button. USB is the interface, and the two LEDs the
 * MCU controls show the radio state and accepted packets. Pin numbers use
 * the PCA10056 mapping, P1.n = 32+n. The radio wiring follows Meshtastic's
 * rak4631 variant: SX1262 on P1.10-P1.15 and P1.06, DIO2 steering the
 * antenna switch, P1.05 powering it, and a 1.8 V TCXO on DIO3. */
#include <Arduino.h>
#include <SPI.h>
#include <Adafruit_TinyUSB.h>
#include "nrf_sdm.h"
#include "nrf_soc.h"
#include "board.h"
extern "C" {
#include "radio_bus.h"
}

enum { RF_CS=42, RF_SCK=43, RF_MOSI=44, RF_MISO=45, RF_BUSY=46, RF_RESET=38, RF_POWER=37,
       LED_READY=35 /* green */, LED_PACKET=36 /* blue */, VBAT=5 /* P0.05, AIN3 */ };
static SPIClass rf(NRF_SPIM3,RF_MISO,RF_SCK,RF_MOSI);

void board_begin(void) {
    pinMode(RF_POWER,OUTPUT); digitalWrite(RF_POWER,HIGH);
    pinMode(LED_READY,OUTPUT); digitalWrite(LED_READY,LOW);
    pinMode(LED_PACKET,OUTPUT); digitalWrite(LED_PACKET,LOW);
    analogReference(AR_INTERNAL_3_0);
    analogReadResolution(12);
    analogSampleTime(40); /* The 1 M / 1.5 M battery divider charges the ADC input slowly. */
    Serial.begin(115200);
}

void board_read_battery(Battery *battery, int64_t now) {
    static int64_t next;
    bool usb=(NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk)!=0;
    if (now<next && usb==(battery->level==BATTERY_USB)) return;
    next=now+30000;

    /* Average four 12-bit readings with a 3 V full scale. RAK's examples
     * and Meshtastic multiply AIN3 by 1.73 to get the cell voltage. While
     * USB powers the charger, this voltage no longer tells us the charge. */
    unsigned sum=0;
    for (int i=0;i<4;i++) sum+=analogRead(VBAT);
    battery->mv=(sum*5190+8192)/16384;
    if (usb) { battery->level=BATTERY_USB; return; }
    if (battery->mv<2500 || battery->mv>4350) { battery->level=BATTERY_UNKNOWN; return; }

    static const unsigned threshold[BATTERY_BARS]={3500,3700,3850,4050};
    int bars=0;
    while (bars<BATTERY_BARS) {
        unsigned mv=threshold[bars];
        if (battery->level>bars) mv-=30;
        if (battery->mv<mv) break;
        bars++;
    }
    battery->level=bars;
}

/* No panel. A failed paint reports oled=0 in status, and the display task
 * only retries every 2.5 seconds. */
bool board_paint(Screen, CardView, const ScopeView *, int, bool) { return false; }
bool board_sleep_picture(void) { return false; }
void board_paper_status(void) { board_print("SXERROR no display\n"); }

void board_bootloader(void) { enterUf2Dfu(); }
bool board_button(void) { return false; }
bool board_touch(void) { return false; }
void board_sleep(void) {
    /* Only RESET wakes the RAK19003 from System OFF. GPIO outputs hold
     * their levels there, so leave the LEDs and antenna switch unpowered. */
    digitalWrite(LED_READY,LOW); digitalWrite(LED_PACKET,LOW);
    digitalWrite(RF_POWER,LOW);
    delay(50); /* Give USB a moment to send SXSLEEP. */
    uint8_t softdevice=0;
    sd_softdevice_is_enabled(&softdevice);
    if (softdevice) sd_power_system_off();
    else NRF_POWER->SYSTEMOFF=1;
    for (;;) __WFE();
}
int board_getchar(void) { return Serial.available() ? Serial.read() : -1; }
void board_print(const char *text) { if (Serial) Serial.print(text); }
bool board_console_open(void) { return (bool)Serial; }
void board_leds(bool ready, bool packet) {
    static int shown=-1;
    int want=ready | packet<<1;
    if (want==shown) return;
    digitalWrite(LED_READY,ready); digitalWrite(LED_PACKET,packet);
    shown=want;
}

int64_t uptime_ms(void) {
    TimeOut_t t;
    vTaskSetTimeOutState(&t);
    uint64_t ticks=((uint64_t)(uint32_t)t.xOverflowCount<<32)|t.xTimeOnEntering;
    return ticks*1000/configTICK_RATE_HZ;
}
int board_free_heap(void) { return dbgHeapFree(); }
uint32_t board_random(void) {
    uint32_t value=0;
    NRF_RNG->TASKS_START=1;
    for (int i=0;i<4;i++) {
        NRF_RNG->EVENTS_VALRDY=0;
        while (!NRF_RNG->EVENTS_VALRDY) {}
        value=(value<<8)|NRF_RNG->VALUE;
    }
    NRF_RNG->TASKS_STOP=1;
    return value;
}
int radio_bus_init(void) {
    pinMode(RF_POWER,OUTPUT); digitalWrite(RF_POWER,HIGH);
    pinMode(RF_CS,OUTPUT); digitalWrite(RF_CS,HIGH);
    pinMode(RF_RESET,OUTPUT); digitalWrite(RF_RESET,HIGH);
    pinMode(RF_BUSY,INPUT); rf.begin();
    return 0;
}
int radio_exchange(const uint8_t *tx,uint8_t *rx,size_t n) {
    delayMicroseconds(2);
    uint32_t start=micros();
    while (digitalRead(RF_BUSY)) if ((uint32_t)(micros()-start)>=100000) return RADIO_TIMEOUT;
    rf.beginTransaction(SPISettings(8000000,MSBFIRST,SPI_MODE0));
    digitalWrite(RF_CS,LOW); rf.transfer(tx,rx,n); digitalWrite(RF_CS,HIGH);
    rf.endTransaction();
    return 0;
}
void radio_reset_pin(bool high) { digitalWrite(RF_RESET,high); }
void radio_delay_us(unsigned us) { delayMicroseconds(us); }
uint32_t radio_clock_us(void) { return micros(); }
unsigned radio_tcxo(void) { return 2; } /* SetDIO3AsTCXOCtrl code for 1.8 V. */
