#ifndef __RGB_H__
#define __RGB_H__

#include "ch32v20x.h"

/* RGB color enumeration */
typedef enum {
    RGB_OFF,
    RGB_RED,
    RGB_GREEN,
    RGB_BLUE,
    RGB_YELLOW,
    RGB_CYAN,
    RGB_MAGENTA,
    RGB_WHITE
} RGB_Color_t;

/* RGB modes */
typedef enum {
    RGB_MODE_SOLID,
    RGB_MODE_BREATH,
    RGB_MODE_FLASH,
    RGB_MODE_STARTUP
} RGB_Mode_t;

/* Initialize RGB pins + PWM */
void RGB_Init(void);

/* Non-blocking mode refresh */
void RGB_Update(void);

/* Set color: per-channel intensity, 0 (off) .. 255 (full) */
void RGB_SetColor(uint8_t r, uint8_t g, uint8_t b);

/* Set specified color always on; brightness 0 (off) .. 255 (full) */
void RGB_SetColorSolid(RGB_Color_t color, uint8_t brightness);

/* Start breathing mode. speed is the phase increment per 25 ms tick in units
 * of 1/65536 of a full cycle; RGB_BREATH_SPEED_DEFAULT corresponds to the
 * previous 0.03 rad/tick. Breathing is only rendered on boards with an RGB
 * LED (KVM-Go, version 1); KeyMod/Mini-KVM have none. */
#define RGB_BREATH_SPEED_DEFAULT 313u
void RGB_SetBreathMode(uint16_t speed);

/* Start monochrome flashing */
void RGB_SetFlashMode(uint16_t interval_ms, RGB_Color_t color);

/* Start power-on three-color flashing */
void RGB_FlashStartupSequence(void);

/* Firmware version verification flash (blocking, call once at startup) */
void RGB_FlashVersionVerify(void);

void Update_SDcard(void);
/* Global millisecond counter */
extern volatile uint32_t systick_ms;

#endif
