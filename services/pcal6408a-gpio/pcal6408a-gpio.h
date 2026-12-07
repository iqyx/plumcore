/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Driver for GPIO over PCAL6408A expander
 *
 * Copyright (c) 2025, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

#pragma once

#include <stdint.h>
#include <main.h>
#include <interfaces/i2c-bus.h>
#include <interfaces/gpio.h>

#define PCAL6408A_GPIO_CACHE_MS 5

typedef enum  {
	PCAL6408A_GPIO_RET_OK = 0,
	PCAL6408A_GPIO_RET_FAILED,
} pcal6408a_gpio_ret_t;

typedef struct pcal6408a_gpio {
	I2cBus *i2c;

	Gpio pin[8];

	/* Input port register and the tick it was read at. Reads of all pins within PCAL6408A_GPIO_CACHE_MS are
	 * served from it, so a scan of all pins costs a single transfer. */
	uint8_t reg_ipr;
	TickType_t reg_ipr_tick;
	uint8_t reg_opr;
	uint8_t reg_cr;
	uint8_t reg_pupd_en;
	uint8_t reg_pupd_sel;

} Pcal6408A;


pcal6408a_gpio_ret_t pcal6408a_gpio_init(Pcal6408A *self, I2cBus *i2c);
pcal6408a_gpio_ret_t pcal6408a_gpio_free(Pcal6408A *self);

