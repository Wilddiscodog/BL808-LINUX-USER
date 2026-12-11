#ifndef HAL_LINUX_H
#define HAL_LINUX_H

#include <stdint.h>

#define SCREEN_WIDTH  800
#define SCREEN_HEIGHT 480

uint32_t hal_get_tick_ms(void);
int hal_linux_init(void);
void hal_linux_deinit(void);

#endif /* HAL_LINUX_H */
