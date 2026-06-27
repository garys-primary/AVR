/*
 * Random resonator synthesizer
 * 16 MHz AVR, 44.1 kHz, 10-bit resistor DAC
 */

#define F_CPU 16000000UL

#include <avr/io.h>
#include <avr/interrupt.h>
#include <stdint.h>

#define N 6
#define BTN_SHORT  PB4
#define BTN_NORMAL PB5
#define TRIGGER_ACTIVE_HIGH 1

#define ADC_SLOP 3
#define TWEAK_LOW 307
#define TWEAK_HIGH 716
#define TWEAK_STEP 8

volatile uint16_t frame = 512;
volatile uint16_t knob[6];

volatile uint8_t activeN = 4;
volatile uint8_t freqCoeff[N];
volatile uint8_t dampLong = 1;
volatile uint8_t dampShort = 100;
volatile uint8_t aggression = 1;

volatile int8_t lowLong[N], bandLong[N];
volatile int8_t lowShort[N], bandShort[N];
volatile int16_t outLong, outShort;

volatile uint8_t envLong, envShort;
volatile uint8_t envStateLong, envStateShort;
volatile uint8_t attackIncLong = 8;
volatile uint8_t attackIncShort = 255;
volatile uint8_t envDecayLong = 5;
volatile uint8_t envDecayShort = 1;

int8_t skewActive[N];
int8_t skewTarget[N];
uint8_t skewIndex;
uint8_t skewMorphIndex;
uint8_t skewRequested;

uint8_t dacD[64];
uint8_t dacB[16];
uint8_t lfsr = 0xA7;
uint8_t adcChan;
uint8_t btnPrev;
uint8_t paramsDirty = 1;
uint8_t bankToggle;

uint16_t tweakLast;
int8_t tweakDir;
uint8_t tweakTurns;

static inline int8_t sat8(int16_t x) {
    if (x > 127) return 127;
    if (x < -128) return -128;
    return (int8_t)x;
}

static inline uint8_t noise8(void) {
    lfsr = (lfsr >> 1) ^ ((uint8_t)(-(int8_t)(lfsr & 1u)) & 0xB8u);
    return lfsr;
}

static inline uint8_t buttonBits(void) {
    uint8_t b = PINB & ((1 << BTN_SHORT) | (1 << BTN_NORMAL));
#if TRIGGER_ACTIVE_HIGH
    return b;
#else
    return (~b) & ((1 << BTN_SHORT) | (1 << BTN_NORMAL));
#endif
}

static inline uint16_t fold10(int16_t x) {
    uint16_t over;
    uint8_t folds;

    if (x < 0) return 0;
    if (x <= 1023) return (uint16_t)x;

    over = (uint16_t)x - 1023;
    folds = ((uint16_t)x) >> 10;
    if (folds > 7) folds = 7;

    x = 1023 - (over >> folds);
    return x < 0 ? 0 : (uint16_t)x;
}

static inline void outputDAC(uint16_t v) {
    PORTD = (PORTD & 0x03) | dacD[v >> 4];
    PORTB = (PORTB & 0xF0) | dacB[v & 15];
}

static inline void tickEnvelope(volatile uint8_t *env,
                                volatile uint8_t *state,
                                uint8_t attack,
                                uint8_t decay) {
    uint16_t next;
    uint8_t drop;

    if (*state == 1) {
        next = (uint16_t)*env + attack;
        if (next >= 255) {
            *env = 255;
            *state = 2;
        } else {
            *env = (uint8_t)next;
        }
    } else if (*state == 2) {
        drop = *env >> decay;
        if (!drop) drop = 1;
        if (*env <= drop) {
            *env = 0;
            *state = 0;
        } else {
            *env -= drop;
        }
    }
}

static inline int16_t renderBank(volatile int8_t *low,
                                 volatile int8_t *band,
                                 uint8_t env,
                                 uint8_t damp) {
    int16_t sum = 0;
    int16_t p;
    int16_t h;
    int16_t input;
    int8_t l;
    int8_t b;
    int8_t hi;
    uint8_t i;
    uint8_t shift = 6 - aggression;

    if (shift < 2) shift = 2;
    input = (((int16_t)noise8() - 128) * env) >> (8 + shift);

    for (i = 0; i < activeN; i++) {
        l = low[i];
        b = band[i];

        p = (int16_t)freqCoeff[i] * b;
        l = sat8((int16_t)l + (p >> 8));

        p = (int16_t)damp * b;
        h = input - l - (p >> 8);
        hi = sat8(h);

        p = (int16_t)freqCoeff[i] * hi;
        b = sat8((int16_t)b + (p >> 8));

        low[i] = l;
        band[i] = b;
        sum += b;
    }

    return sum;
}

ISR(TIMER1_COMPA_vect) {
    int16_t mix;

    outputDAC(frame);

    tickEnvelope(&envLong, &envStateLong, attackIncLong, envDecayLong);
    tickEnvelope(&envShort, &envStateShort, attackIncShort, envDecayShort);

    bankToggle ^= 1;
    if (bankToggle) {
        outLong = renderBank(lowLong, bandLong, envLong, dampLong);
    } else {
        outShort = renderBank(lowShort, bandShort, envShort, dampShort);
    }

    mix = 512;
    mix += (outLong * 23) >> 5;
    mix += outShort >> 1;
    frame = fold10(mix);
}

void triggerLong(void) {
    uint8_t i;

    envLong = 0;
    envStateLong = 1;
    for (i = 0; i < N; i++) {
        lowLong[i] = 0;
        bandLong[i] = 0;
    }
}

void triggerShort(void) {
    uint8_t i;

    envShort = 0;
    envStateShort = 1;
    for (i = 0; i < N; i++) {
        lowShort[i] = 0;
        bandShort[i] = 0;
    }
}

void updateParams(void) {
    uint8_t coeff[N];
    uint8_t localN;
    uint8_t localAggression;
    uint8_t localDampLong;
    uint8_t localDampShort;
    uint8_t localAttackLong;
    uint8_t localAttackShort;
    uint8_t localEnvDecayLong;
    uint8_t i;
    uint8_t s;
    uint16_t rootHz;
    uint16_t spacingHz;
    int16_t hz;
    int16_t skew;
    uint16_t attackBase;

    rootHz = 30 + ((uint32_t)knob[0] * 1970 >> 10);
    spacingHz = ((uint32_t)knob[2] * 700) >> 10;
    localN = 1 + ((uint32_t)knob[1] * N >> 10);
    if (localN > N) localN = N;

    localAggression = 1 + (knob[3] >> 8);
    if (localAggression > 4) localAggression = 4;

    localDampLong = 1 + ((1023 - knob[5]) >> 9);
    localDampShort = (uint8_t)(localDampLong * 100u);

    attackBase = 1 + ((1023 - knob[4]) >> 4);
    localAttackLong = attackBase > 255 ? 255 : (uint8_t)attackBase;
    attackBase = (uint16_t)localAttackLong * 100u;
    localAttackShort = attackBase > 255 ? 255 : (uint8_t)attackBase;

    localEnvDecayLong = 2 + (knob[5] >> 8);
    if (localEnvDecayLong > 5) localEnvDecayLong = 5;

    for (i = 0; i < N; i++) {
        skew = ((int16_t)skewActive[i] * (knob[3] & 255)) >> 8;
        hz = (int16_t)rootHz + (int16_t)(spacingHz * i) + skew;
        if (hz < 20) hz = 20;
        if (hz > 3200) hz = 3200;

        coeff[i] = ((uint32_t)hz * 75) >> 10;
        if (coeff[i] < 1) coeff[i] = 1;
        if (coeff[i] > 240) coeff[i] = 240;
    }

    s = SREG;
    cli();

    activeN = localN;
    aggression = localAggression;
    dampLong = localDampLong;
    dampShort = localDampShort;
    attackIncLong = localAttackLong;
    attackIncShort = localAttackShort;
    envDecayLong = localEnvDecayLong;
    envDecayShort = 1;

    for (i = 0; i < N; i++) freqCoeff[i] = coeff[i];

    SREG = s;
    paramsDirty = 0;
}

void requestSkew(void) {
    skewRequested = 1;
    skewIndex = 0;
}

void serviceSkew(void) {
    int8_t a;

    if (skewRequested) {
        skewTarget[skewIndex] = (int8_t)noise8();
        skewIndex++;
        if (skewIndex >= N) {
            skewRequested = 0;
            skewMorphIndex = 0;
        }
        return;
    }

    a = skewActive[skewMorphIndex];
    if (a < skewTarget[skewMorphIndex]) {
        skewActive[skewMorphIndex] = a + 1;
        paramsDirty = 1;
    } else if (a > skewTarget[skewMorphIndex]) {
        skewActive[skewMorphIndex] = a - 1;
        paramsDirty = 1;
    }

    skewMorphIndex++;
    if (skewMorphIndex >= N) skewMorphIndex = 0;
}

void detectTweak(uint16_t v) {
    int16_t delta;
    int8_t dir;

    if (v < TWEAK_LOW || v > TWEAK_HIGH) {
        tweakDir = 0;
        tweakTurns = 0;
        tweakLast = v;
        return;
    }

    delta = (int16_t)v - tweakLast;
    if (delta > TWEAK_STEP) dir = 1;
    else if (delta < -TWEAK_STEP) dir = -1;
    else return;

    if (tweakDir && dir != tweakDir) {
        tweakTurns++;
        if (tweakTurns >= 4) {
            requestSkew();
            tweakTurns = 0;
        }
    }

    tweakDir = dir;
    tweakLast = v;
}

void readButtons(void) {
    uint8_t b = buttonBits();
    uint8_t rise = b & ~btnPrev;

    if (rise & (1 << BTN_SHORT)) triggerShort();
    if (rise & (1 << BTN_NORMAL)) triggerLong();

    btnPrev = b;
}

void readADC(void) {
    uint16_t v;
    uint16_t old;

    if (ADCSRA & (1 << ADSC)) return;

    v = ADCW;
    old = knob[adcChan];
    knob[adcChan] = v;

    if (v > old + ADC_SLOP || old > v + ADC_SLOP) paramsDirty = 1;
    if (adcChan == 5) detectTweak(v);

    adcChan++;
    if (adcChan >= 6) adcChan = 0;

    ADMUX = adcChan;
    ADCSRA |= (1 << ADSC);
}

void initDACMap(void) {
    uint8_t i;

    for (i = 0; i < 64; i++) {
        dacD[i] =
            ((i & 32) ? (1 << PD2) : 0) |
            ((i & 16) ? (1 << PD3) : 0) |
            ((i &  8) ? (1 << PD4) : 0) |
            ((i &  4) ? (1 << PD5) : 0) |
            ((i &  2) ? (1 << PD6) : 0) |
            ((i &  1) ? (1 << PD7) : 0);
    }

    for (i = 0; i < 16; i++) {
        dacB[i] =
            ((i & 8) ? (1 << PB0) : 0) |
            ((i & 4) ? (1 << PB1) : 0) |
            ((i & 2) ? (1 << PB2) : 0) |
            ((i & 1) ? (1 << PB3) : 0);
    }
}

void initIO(void) {
    DDRD = 0b11111100;
    DDRB = 0b00001111;

#if TRIGGER_ACTIVE_HIGH
    PORTB &= ~((1 << BTN_SHORT) | (1 << BTN_NORMAL));
#else
    PORTB |= (1 << BTN_SHORT) | (1 << BTN_NORMAL);
#endif
}

void initTimer(void) {
    OCR1A = 362;
    TCCR1A = 0;
    TCCR1B = (1 << CS10) | (1 << WGM12);
    TIMSK = (1 << OCIE1A);
}

void initADC(void) {
    ADMUX = 0;
    ADCSRA = (1 << ADEN) | (1 << ADPS2) | (1 << ADPS0) | (1 << ADSC);
}

int main(void) {
    uint8_t i;

    cli();

    initDACMap();
    initIO();
    initADC();
    initTimer();

    for (i = 0; i < N; i++) {
        skewActive[i] = 0;
        skewTarget[i] = 0;
    }

    btnPrev = buttonBits();
    updateParams();

    sei();

    while (1) {
        readADC();
        readButtons();
        serviceSkew();
        if (paramsDirty) updateParams();
    }

    return 0;
}
