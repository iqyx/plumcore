/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * nwdaq-main-hh1 battery monitor application
 *
 * Copyright (c) 2026, Marek Koza (qyx@krtko.org)
 * All rights reserved.
 */

#include <string.h>
#include <stdio.h>

#include <main.h>

#include <interfaces/servicelocator.h>
#include <interfaces/power.h>
#include <interfaces/sensor.h>
#include <interfaces/stream.h>
#include <interfaces/led.h>
#include <interfaces/led-sequences.h>
#include "app.h"

#if defined(CONFIG_APPLET_UPDATER_GUI)
	#include <applets/updater/updater.h>
#endif

#define MODULE_NAME "hh1"

#define APP_BATTERY_W 28
#define APP_BATTERY_H 46

/* Battery-current status blinks for led_bat: red for a high current, orange for a moderate one and green
 * when the battery is nearly idle. The green uses the same green:blue tint as the other status LEDs. */
#define LED_SEQ_RED_BLINK LED_SEQ { \
	LED_SEQ_SET | LED_SEQ_RGB(255, 0, 0) | LED_SEQ_TIME_MS(256), \
	LED_SEQ_SET | LED_SEQ_OFF | LED_SEQ_TIME_MS(256), \
	LED_SEQ_END \
}

#define LED_SEQ_ORANGE_BLINK LED_SEQ { \
	LED_SEQ_SET | LED_SEQ_RGB(255, 64, 0) | LED_SEQ_TIME_MS(256), \
	LED_SEQ_SET | LED_SEQ_OFF | LED_SEQ_TIME_MS(256), \
	LED_SEQ_END \
}

#define LED_SEQ_GREEN_BLINK LED_SEQ { \
	LED_SEQ_SET | LED_SEQ_RGB(0, 255, 15) | LED_SEQ_TIME_MS(256), \
	LED_SEQ_SET | LED_SEQ_OFF | LED_SEQ_TIME_MS(256), \
	LED_SEQ_END \
}

/* Read a sensor value in its SI base units, returning zero if the sensor is missing or fails. */
static float app_read_sensor(Sensor *sensor) {
	float value = 0.0f;
	if (sensor != NULL) {
		sensor->vmt->value_f(sensor, &value);
	}
	return value;
}


/* Reflect the charging current on led_bat: blink red above 100 mA, orange from 10 to 100 mA and green below
 * 10 mA. bat_current is signed and positive while charging; a negative (discharging) current switches the LED
 * off. The sequence is only pushed when the band changes, so the blink keeps running smoothly instead of
 * restarting on every call. */
static void app_update_bat_led(App *self) {
	if (self->led_bat == NULL) {
		return;
	}

	float current = app_read_sensor(self->bat_current);

	const led_seq_item_t *seq;
	if (current > 0.1f) {
		seq = LED_SEQ_RED_BLINK;
	} else if (current >= 0.01f) {
		seq = LED_SEQ_ORANGE_BLINK;
	} else if (current >= 0.005f) {
		seq = LED_SEQ_GREEN_BLINK;
	} else {
		/* Discharging: keep the LED dark. */
		seq = LED_SEQ_STOP;
	}

	if (seq != self->bat_led_seq) {
		self->led_bat->vmt->sequence(self->led_bat, seq);
		self->bat_led_seq = seq;
	}
}


/* Draw a vertical 14500 cell on a painter with a 10-bar state-of-charge gauge inside it and a text
 * readout to its right. (x, y) is the top-left corner of the cell's bounding box (positive terminal
 * included). The cell is two rectangles: a framed body and a small solid positive terminal button on
 * top. soc is a 0.0f..1.0f ratio; voltage and current are in SI base units (V, A) and the current
 * sign decides the charging/discharging status. The overall size is set by APP_BATTERY_W/H. */
static void app_draw_battery(Painter *painter, int16_t x, int16_t y, float soc, float voltage, float current) {
	const uint16_t term_w = 12;          /* positive terminal button on top */
	const uint16_t term_h = 6;
	const uint16_t body_w = APP_BATTERY_W;
	const uint16_t body_h = APP_BATTERY_H - term_h;
	const int16_t inset = 4;             /* body frame + padding before the bars start */
	const int16_t text_x = x + (int16_t)body_w + 6;
	const int16_t line_h = 10;
	const int bars_total = 10;

	if (soc < 0.0f) {
		soc = 0.0f;
	}
	if (soc > 1.0f) {
		soc = 1.0f;
	}
	int bars_on = (int)(soc * bars_total + 0.5f);
	int16_t body_y = y + (int16_t)term_h;

	painter->vmt->begin(painter);

	/* Positive terminal button on top, a solid black nub, horizontally centred. */
	painter->vmt->set_pen(painter, 0xff000000, 1);
	painter->vmt->set_brush(painter, 0xff000000);
	painter->vmt->rect(painter, x + (int16_t)(body_w - term_w) / 2, y + 2, term_w, term_h);

	/* Body: a white cell with a chunky black frame. */
	painter->vmt->set_pen(painter, 0xff000000, 2);
	painter->vmt->set_brush(painter, 0xffffffff);
	painter->vmt->rect(painter, x, body_y, body_w, body_h);

	/* Ten horizontal SoC bars filling the body interior from the bottom up: the first bars_on are
	 * solid, the rest are left empty (white with a thin outline) so the gauge always shows "n of ten". */
	int16_t inner_x = x + inset;
	int16_t inner_y = body_y + inset;
	uint16_t inner_w = body_w - 2 * inset;
	uint16_t inner_h = body_h - 2 * inset;
	uint16_t slot = inner_h / bars_total;
	uint16_t bar_h = (slot > 1) ? (slot - 1) : 1;

	for (int i = 0; i < bars_total; i++) {
		int16_t bar_y = inner_y + (int16_t)(inner_h - (i + 1) * slot);
		painter->vmt->set_pen(painter, (i < bars_on) ? 0xff000000 : 0xffffffff, 1);
		painter->vmt->set_brush(painter, (i < bars_on) ? 0xff000000 : 0xffffffff);
		painter->vmt->rect(painter, inner_x, bar_y, inner_w, bar_h);
	}

	painter->vmt->set_pen(painter, 0xff444444, 1);
	painter->vmt->set_brush(painter, 0xff444444);
	painter->vmt->rect(painter, x + APP_BATTERY_W, y, 120 - APP_BATTERY_W, 48);

	/* Text readout to the right: a bold charging/discharging status, then SoC, voltage and current. */
	char line[24];
	int32_t mv = (int32_t)(voltage * 1000.0f);
	int32_t ma = (int32_t)(current * 1000.0f);

	painter->vmt->set_pen(painter, 0xffffffff, 1);
	painter->vmt->set_font(painter, PAINTER_FONT_BOLD, NULL);
	painter->vmt->text(painter, text_x, body_y, current >= 0.0f ? "Charging" : "Discharging");

	painter->vmt->set_font(painter, PAINTER_FONT_NORMAL, NULL);
	snprintf(line, sizeof(line), "SoC: %ld%%", (int32_t)(soc * 100.0f + 0.5f));
	painter->vmt->text(painter, text_x, body_y + line_h, line);
	snprintf(line, sizeof(line), "%ld.%02ld V", mv / 1000, (mv % 1000) / 10);
	painter->vmt->text(painter, text_x, body_y + 2 * line_h, line);
	snprintf(line, sizeof(line), "%ld mA", ma);
	painter->vmt->text(painter, text_x, body_y + 3 * line_h, line);

	painter->vmt->end(painter);
}


static void app_task(void *p) {
	App *self = p;

	/* Start charging the battery. */
	self->charger->vmt->enable(self->charger, true);

	self->charger->vmt->set_current_limit(self->charger, 1.5f);

	while (true) {
		/* Reflect the battery current on the status LED. */
		app_update_bat_led(self);

		/* Read the fuel gauge sensors (SI base units) and write the battery status to the serial
		 * console, scaled back to the human-friendly display units. */
		char s[96];
		snprintf(s, sizeof(s), "Vbat: %ld mV  Ibat: %ld mA  SoC: %ld %%  SoH: %ld %%  Qrem: %ld mAh\r\n",
			(int32_t)(app_read_sensor(self->bat_voltage) * 1000.0f),
			(int32_t)(app_read_sensor(self->bat_current) * 1000.0f),
			(int32_t)(app_read_sensor(self->bat_soc) * 100.0f),
			(int32_t)(app_read_sensor(self->bat_soh) * 100.0f),
			(int32_t)(app_read_sensor(self->bat_remaining) * 1000.0f));
		if (self->console != NULL) {
			self->console->vmt->write(self->console, s, strlen(s));
		}


		vTaskDelay(1000);
	}
	vTaskDelete(NULL);
}


/* Bring up the full-screen GUI window manager on the LCD. The gui-wm-fs service runs a compositor on
 * the discovered framebuffer and lays out a top status bar and a bottom button bar; the keypad, if
 * present, drives its input. */
static app_ret_t app_setup_ui(App *self) {
	if (self->lcd == NULL) {
		return APP_RET_FAILED;
	}

	struct gui_wm_fs_conf gui_conf = {
		.fb = self->lcd,
		.event = self->keypad,
		.beeper = self->beeper,
		.pm = self->pm,
		.bat_soc = self->bat_soc,
		.bat_current = self->bat_current,
		.bat_voltage = self->bat_voltage,
		.bat_remaining = self->bat_remaining,
		.bat_full = self->bat_full,
		.source1_voltage = self->charger_vac1,
		.source2_voltage = self->charger_vac2,
		.source_current = self->charger_ibus,
		.clock = self->rtc,
		.accel = self->accel,
		.media = self->sd,
		.off_state = PM_STATE_D3,
		.on_state = PM_STATE_D0,
		.onoff_event = EV_KEY_ONOFF,
	};
	if (gui_wm_fs_init(&self->gui, &gui_conf) != GUI_WM_FS_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the GUI"));
		return APP_RET_FAILED;
	}
	iservicelocator_add(locator, ISERVICELOCATOR_TYPE_CONF, (Interface *)&self->gui.conf_tree.gui.conf, "service gui");
	iservicelocator_add(locator, ISERVICELOCATOR_TYPE_CONF, (Interface *)&self->gui.launcher.conf_tree.launcher.conf,
		"service launcher");

	#if defined(CONFIG_APPLET_UPDATER_GUI)
		/* The updater applet shows its notifications through the window manager. */
		updater_conf.gui = &self->gui;
	#endif

	return APP_RET_OK;
}


/* Bring up the configuration storage on the "conf" flash partition. */
static app_ret_t app_setup_conf(App *self) {
	self->conf_flash = NULL;
	if (iservicelocator_query_name_type(locator, "conf", ISERVICELOCATOR_TYPE_FLASH, (Interface **)&self->conf_flash) != ISERVICELOCATOR_RET_OK) {
		/* Initialize anyway, the save/load jobs then fail instead of being unusable. */
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("conf flash partition not found"));
	}

	const struct conf_cbor_conf conf_cbor_conf = {
		.flash = self->conf_flash,
	};
	if (conf_cbor_init(&self->conf_cbor, &conf_cbor_conf) != CONF_CBOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot initialize the configuration storage"));
		return APP_RET_FAILED;
	}

	return APP_RET_OK;
}


/* Load the stored configuration using the conf-load job, wait for the run to end and log its result. */
static app_ret_t app_load_conf(App *self) {
	Job *job = &self->conf_cbor.jobs.load.job;
	if (job->vmt->start(job) != JOB_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the configuration load"));
		return APP_RET_FAILED;
	}

	enum job_state state = JOB_STATE_RUNNING;
	while (job->vmt->get_state(job, &state) == JOB_RET_OK && state != JOB_STATE_SCHEDULED) {
		vTaskDelay(10);
	}

	enum job_result result = JOB_RESULT_NONE;
	char msg[64];
	job->vmt->get_result(job, &result, msg, sizeof(msg));
	if (result != JOB_RESULT_SUCCESSFUL) {
		u_log(system_log, LOG_TYPE_WARN, U_LOG_MODULE_PREFIX("configuration load failed: %s"), msg);
		return APP_RET_FAILED;
	}
	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("configuration loaded"));
	return APP_RET_OK;
}


/* Read the string leaf @p leaf, a direct child of the Conf tree advertised as @p root. The returned @p val
 * points to the node's own storage. Fails if the tree or the leaf does not exist or the leaf is not a string. */
static conf_ret_t app_conf_str(const char *root, const char *leaf, union conf_val *val) {
	Conf *node = NULL;
	if (iservicelocator_query_name_type(locator, root, ISERVICELOCATOR_TYPE_CONF, (Interface **)&node) != ISERVICELOCATOR_RET_OK) {
		return CONF_RET_FAILED;
	}

	/* Walk the children of the root looking for the leaf by name. */
	Conf *child = NULL;
	if (node->vmt->walk(node, CONF_DIR_CHILD, &child) != CONF_RET_OK) {
		return CONF_RET_FAILED;
	}
	while (child != NULL) {
		const char *name = NULL;
		enum conf_type type = CONF_NONE;
		enum conf_flag flags = 0;
		if (child->vmt->stat(child, &name, &type, &flags) == CONF_RET_OK && name != NULL && !strcmp(name, leaf)) {
			if (type != CONF_STR) {
				return CONF_RET_FAILED;
			}
			return child->vmt->read(child, val);
		}
		if (child->vmt->walk(child, CONF_DIR_NEXT, &child) != CONF_RET_OK) {
			break;
		}
	}

	return CONF_RET_FAILED;
}


/* Build the device name "<hostname> (<sn>)", or just "<hostname>" when the /mib/sn string is missing or empty.
 * The port name is used when the hostname is missing or empty. */
static void app_setup_device_name(App *self) {
	union conf_val hostname = {0};
	if (app_conf_str("system", "hostname", &hostname) != CONF_RET_OK || hostname.str.len == 0) {
		hostname.str.buf = PORT_NAME;
		hostname.str.len = strlen(PORT_NAME);
	}

	/* Append the serial number in parentheses when the MIB holds a nonempty one. */
	union conf_val sn = {0};
	if (app_conf_str("mib", "sn", &sn) == CONF_RET_OK && sn.str.len > 0) {
		snprintf(self->device_name, sizeof(self->device_name), "%.*s (%.*s)", (int)hostname.str.len,
		         hostname.str.buf, (int)sn.str.len, sn.str.buf);
	} else {
		snprintf(self->device_name, sizeof(self->device_name), "%.*s", (int)hostname.str.len, hostname.str.buf);
	}
}


/* Publish the battery and charger sensors as sensor/<name> into the local message queue every second, so a BLE
 * client polling the message queue can read them. A sensor not found is skipped. */
static app_ret_t app_setup_sensor_source(App *self) {
	Mq *mq = NULL;
	if (iservicelocator_query_type_id(locator, ISERVICELOCATOR_TYPE_MQ, 0, (Interface **)&mq) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("no message queue, sensors not published"));
		return APP_RET_FAILED;
	}

	/* The unused entries are zeroed, terminating the list. */
	memcpy(self->sensor_source_sensors, (const struct mq_sensor_source_sensor[APP_SENSOR_SOURCE_SENSORS]) {
		{self->bat_voltage, "sensor/bat_voltage"},
		{self->bat_current, "sensor/bat_current"},
		{self->bat_soc, "sensor/bat_soc"},
		{self->bat_soh, "sensor/bat_soh"},
		{self->bat_remaining, "sensor/bat_remaining"},
		{self->bat_full, "sensor/bat_full"},
		{self->charger_vac1, "sensor/charger_vac1"},
		{self->charger_vac2, "sensor/charger_vac2"},
		{self->charger_ibus, "sensor/charger_ibus"},
	}, sizeof(self->sensor_source_sensors));

	mq_sensor_source_init(&self->sensor_source, &(const struct mq_sensor_source_conf) {
		.mq = mq,
		.clock = self->rtc,
		.sensors = self->sensor_source_sensors,
		.period_ms = 1000,
	});
	if (mq_sensor_source_start(&self->sensor_source) != MQ_SENSOR_SOURCE_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the sensor source"));
		return APP_RET_FAILED;
	}

	return APP_RET_OK;
}


/* Create the RemoteInterface instances exported by the transports (BLE, USB): the remote configuration, this
 * device's own flash and the local message queue. Done before the transports start, they size their message
 * buffers from the advertised interfaces. */
static app_ret_t app_setup_remote(App *self) {
	/* Export the remote configuration protocol as a single-session RemoteInterface. proto-conf predates
	 * RemoteInterface, so it is wired to the proxy's session Datagram. It runs with a NULL root, exposing
	 * every Conf tree advertised via the service locator, each mounted under its (space-delimited) name. The
	 * load and save commands run the conf-cbor jobs. */
	if (remote_interface_proxy_init(&self->conf_proxy, &(const struct remote_interface_proxy_conf) {
		.desc = {
			.protocol = "conf",
			.protocol_version = "1.0.0",
			.mtu = CONFIG_SERVICE_PROTO_CONF_MAX_DATAGRAM_LEN,
			.max_sessions = 1,
			.session_idle_ms = 0,
		},
		.queue_len = 2,
	}) != REMOTE_INTERFACE_PROXY_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the conf proxy"));
		return APP_RET_FAILED;
	}
	if (proto_conf_init(&self->proto_conf, &(const struct proto_conf_conf) {
		.d = &self->conf_proxy.sessions[0].dgram,
		.root = NULL,
		.load = &self->conf_cbor.jobs.load.job,
		.save = &self->conf_cbor.jobs.save.job,
	}) != PROTO_CONF_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start proto-conf"));
		return APP_RET_FAILED;
	}
	iservicelocator_add(locator, ISERVICELOCATOR_TYPE_REMOTE_INTERFACE, (Interface *)&self->conf_proxy.iface, "conf");

	/* Export this device's own flash, served by nbus-flash, as "flash". */
	if (remote_interface_proxy_init(&self->flash_proxy, &(const struct remote_interface_proxy_conf) {
		.desc = {
			.protocol = "flash",
			.protocol_version = "1.0.0",
			.mtu = NBUS_FLASH_RX_BUF_LEN,
			.max_sessions = 1,
			.session_idle_ms = 0,
		},
		.queue_len = 2,
	}) != REMOTE_INTERFACE_PROXY_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the flash proxy"));
		return APP_RET_FAILED;
	}
	if (nbus_flash_init(&self->nbus_flash, &self->flash_proxy.sessions[0].dgram) != NBUS_FLASH_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start nbus-flash"));
		return APP_RET_FAILED;
	}
	iservicelocator_add(locator, ISERVICELOCATOR_TYPE_REMOTE_INTERFACE, (Interface *)&self->flash_proxy.iface, "flash");

	/* Export the local message queue, served by the nbus-mq-poll bridge, as "mq". */
	Mq *mq = NULL;
	if (iservicelocator_query_type_id(locator, ISERVICELOCATOR_TYPE_MQ, 0, (Interface **)&mq) == ISERVICELOCATOR_RET_OK) {
		if (remote_interface_proxy_init(&self->mq_proxy, &(const struct remote_interface_proxy_conf) {
			.desc = {
				.protocol = "mq",
				.protocol_version = "1.0.0",
				.mtu = NBUS_MQ_POLL_NBUS_BUF_LEN,
				.max_sessions = 1,
				.session_idle_ms = 0,
			},
			.queue_len = 2,
		}) != REMOTE_INTERFACE_PROXY_RET_OK) {
			u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the mq proxy"));
			return APP_RET_FAILED;
		}
		nbus_mq_poll_init(&self->nbus_mq_poll, &(const struct nbus_mq_poll_conf) {
			.mq = mq,
			.d = &self->mq_proxy.sessions[0].dgram,
			.topic = "#",
			.device_name = "nwdaq-main-hh1",
		});
		nbus_mq_poll_start(&self->nbus_mq_poll);
		iservicelocator_add(locator, ISERVICELOCATOR_TYPE_REMOTE_INTERFACE, (Interface *)&self->mq_proxy.iface, "mq");
	} else {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("no message queue, mq not exported"));
	}

	return APP_RET_OK;
}


#if defined(CONFIG_APP_HH1_PROFILE_FF14_FORCE)
/* Bring up nbus2 on the backplane stream and start pulling measured values from the measurement
 * card's nbus-mq-poll service into the local message queue. */
static app_ret_t app_setup_backplane(App *self) {
	Stream *nbus_stream = NULL;
	if (iservicelocator_query_name_type(locator, "nbus", ISERVICELOCATOR_TYPE_STREAM, (Interface **)&nbus_stream) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("no nbus stream, backplane not available"));
		return APP_RET_FAILED;
	}

	/* The Uart interface of the backplane, if advertised, lets proto-dgstream separate the frames with precisely
	 * timed idle periods. */
	Uart *nbus_uart = NULL;
	iservicelocator_query_name_type(locator, "nbus", ISERVICELOCATOR_TYPE_UART, (Interface **)&nbus_uart);

	self->mq = NULL;
	if (iservicelocator_query_type_id(locator, ISERVICELOCATOR_TYPE_MQ, 0, (Interface **)&self->mq) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("no message queue found"));
		return APP_RET_FAILED;
	}

	/* Frame nbus2 datagrams onto the backplane byte stream. The crypto scheme and MAC key must match
	 * the measurement card so the two peers interoperate. */
	Datagram *nbus_dgram = NULL;
	proto_dgstream_init(&self->nbus_dgstream, nbus_stream, nbus_uart);
	proto_dgstream_get_datagram(&self->nbus_dgstream, &nbus_dgram);

	const struct nbus_config nbus_config = {
		.dgram = nbus_dgram,
		.tx_crypto = NBUS_CRYPTO_BLAKE2S_SIV,
		.rx_crypto = NBUS_CRYPTO_BLAKE2S_SIV | NBUS_CRYPTO_CHACHA20_HALFSIPHASH,
	};
	nbus_init(&self->nbus, &nbus_config);
	nbus_set_mac_key(&self->nbus, (uint8_t *)"abcd", 4);

	/* Bind a local socket and connect it to the measurement card's nbus-mq-poll endpoint at
	 * SID 00000012, ep 1. */
	const uint8_t local_id[4] = {0x00, 0x00, 0x00, 0x20};
	const uint8_t poll_id[4] = {0x00, 0x00, 0x00, 0x12};
	self->nbus_mq_socket = nbus_socket_allocate(&self->nbus);
	nbus_socket_bind(self->nbus_mq_socket, local_id, 1);
	nbus_socket_connect(self->nbus_mq_socket, poll_id, 1);

	const struct nbus_mq_client_conf mq_client_conf = {
		.mq = self->mq,
		.d = &self->nbus_mq_socket->datagram,
		.poll_interval_ms = 50,
		.topic_prefix = "ff14",
	};
	nbus_mq_client_init(&self->nbus_mq, &mq_client_conf);
	nbus_mq_client_start(&self->nbus_mq);

	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("nbus-mq-client polling %02x%02x%02x%02x ep %d"), poll_id[0], poll_id[1], poll_id[2], poll_id[3], 1);

	/* Bind a second local socket and connect it to the measurement card's nbus-flash endpoint at
	 * SID 00000010, ep 1. A distinct local endpoint (ep 2) keeps its responses separate from the
	 * mq-client socket above, which binds the same node ID on ep 1 (the nbus2 receive path matches on
	 * the local address only). */
	const uint8_t flash_id[4] = {0x00, 0x00, 0x00, 0x10};
	self->nbus_flash_socket = nbus_socket_allocate(&self->nbus);
	nbus_socket_bind(self->nbus_flash_socket, local_id, 2);
	nbus_socket_connect(self->nbus_flash_socket, flash_id, 1);

	/* Export the measurement card's flash as "ff14 flash" and relay its session to the remote nbus-flash
	 * service over this socket, so a BLE client transparently accesses the measurement card's flash. */
	if (remote_interface_proxy_init(&self->ff14_flash_proxy, &(const struct remote_interface_proxy_conf) {
		.desc = {
			.protocol = "flash",
			.protocol_version = "1.0.0",
			.mtu = NBUS_FLASH_PROXY_BUF_LEN,
			.max_sessions = 1,
			.session_idle_ms = 0,
		},
		.queue_len = 2,
	}) != REMOTE_INTERFACE_PROXY_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the ff14 flash proxy"));
		return APP_RET_FAILED;
	}
	iservicelocator_add(locator, ISERVICELOCATOR_TYPE_REMOTE_INTERFACE, (Interface *)&self->ff14_flash_proxy.iface, "ff14 flash");

	const struct nbus_flash_proxy_conf flash_proxy_conf = {
		.client = &self->ff14_flash_proxy.sessions[0].dgram,
		.remote = &self->nbus_flash_socket->datagram,
	};
	nbus_flash_proxy_init(&self->nbus_flash_proxy, &flash_proxy_conf);
	nbus_flash_proxy_start(&self->nbus_flash_proxy);

	u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("nbus-flash-proxy forwarding to %02x%02x%02x%02x ep %d"), flash_id[0], flash_id[1], flash_id[2], flash_id[3], 1);
	return APP_RET_OK;
}


/* Convert the measurement card's channels 0-3 (republished as ff14/out/ch<n>) into force channels 0-3
 * published as math/force<n>. The channels start with identity coefficients, the calibration is set through
 * the "compensation" configuration tree advertised below (saved and loaded with the rest of the configuration).
 * A channel calibrated by a sensor certificate publishes on math/force<n>/<sn> instead (see sensor-calibration.c). */
static app_ret_t app_setup_force(App *self) {
	if (mq_compensation_init(&self->force, self->mq) != MQ_COMPENSATION_RET_OK) {
		return APP_RET_FAILED;
	}

	for (unsigned int i = 0; i < 4; i++) {
		struct mq_compensation_channel_conf conf = {
			.x_ref = 0.0f,
			.c = {0.0f, 1.0f},
			.exp = 1.0f,
			.t_ref = MQ_COMPENSATION_DEFAULT_TEMP_C,
			.tc1 = 0.0f,
			.tc2 = 0.0f,
		};
		snprintf(conf.name, sizeof(conf.name), "force%u", i);
		snprintf(conf.input_topic, sizeof(conf.input_topic), "ff14/out/ch%u", i);
		snprintf(conf.output_topic, sizeof(conf.output_topic), "math/force%u", i);
		mq_compensation_add_channel(&self->force, &conf);
	}

	if (mq_compensation_start(&self->force, 1) != MQ_COMPENSATION_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("cannot start the force compensation"));
		return APP_RET_FAILED;
	}

	Conf *conf = NULL;
	mq_compensation_get_conf(&self->force, &conf);
	iservicelocator_add(locator, ISERVICELOCATOR_TYPE_CONF, (Interface *)conf, "channels math");

	return APP_RET_OK;
}
#endif


app_ret_t app_init(App *self) {
	memset(self, 0, sizeof(App));

	/* Discover the battery charging power device advertised by the BQ25798 charger driver. */
	self->charger = NULL;
	if (iservicelocator_query_name_type(locator, "charger", ISERVICELOCATOR_TYPE_POWER, (Interface **)&self->charger) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("charger power device not found"));
		return APP_RET_FAILED;
	}

	/* Discover the serial console stream the port advertises for the fuel gauge readout. */
	self->console = NULL;
	if (iservicelocator_query_name_type(locator, "console", ISERVICELOCATOR_TYPE_STREAM, (Interface **)&self->console) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("console stream not found"));
	}

	/* Discover the battery fuel gauge sensors advertised by the BQ27441 driver. */
	iservicelocator_query_name_type(locator, "bat_voltage", ISERVICELOCATOR_TYPE_SENSOR, (Interface **)&self->bat_voltage);
	iservicelocator_query_name_type(locator, "bat_current", ISERVICELOCATOR_TYPE_SENSOR, (Interface **)&self->bat_current);
	iservicelocator_query_name_type(locator, "bat_soc", ISERVICELOCATOR_TYPE_SENSOR, (Interface **)&self->bat_soc);
	iservicelocator_query_name_type(locator, "bat_soh", ISERVICELOCATOR_TYPE_SENSOR, (Interface **)&self->bat_soh);
	iservicelocator_query_name_type(locator, "bat_remaining", ISERVICELOCATOR_TYPE_SENSOR, (Interface **)&self->bat_remaining);
	iservicelocator_query_name_type(locator, "bat_full", ISERVICELOCATOR_TYPE_SENSOR, (Interface **)&self->bat_full);

	/* Discover the charger power source voltages advertised by the BQ25798 driver. */
	iservicelocator_query_name_type(locator, "charger_vac1", ISERVICELOCATOR_TYPE_SENSOR, (Interface **)&self->charger_vac1);
	iservicelocator_query_name_type(locator, "charger_vac2", ISERVICELOCATOR_TYPE_SENSOR, (Interface **)&self->charger_vac2);
	iservicelocator_query_name_type(locator, "charger_ibus", ISERVICELOCATOR_TYPE_SENSOR, (Interface **)&self->charger_ibus);

	/* Discover the RTC wall clock advertised by the port. */
	self->rtc = NULL;
	if (iservicelocator_query_name_type(locator, "rtc", ISERVICELOCATOR_TYPE_CLOCK, (Interface **)&self->rtc) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("RTC not found"));
	}

	/* Discover the accelerometer advertised by the port. */
	self->accel = NULL;
	if (iservicelocator_query_name_type(locator, "accel", ISERVICELOCATOR_TYPE_WAVEFORM_SOURCE, (Interface **)&self->accel) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("accelerometer not found"));
	}

	/* Discover the SD card advertised by the port. */
	self->sd = NULL;
	if (iservicelocator_query_name_type(locator, "sd", ISERVICELOCATOR_TYPE_BLOCK, (Interface **)&self->sd) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("SD card not found"));
	}
	self->sd_fs = NULL;
	if (iservicelocator_query_name_type(locator, "sd", ISERVICELOCATOR_TYPE_FS, (Interface **)&self->sd_fs) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("SD card filesystem not found"));
	}

	/* Discover the battery status LED advertised by the port, blinked to reflect the battery current. */
	self->led_bat = NULL;
	if (iservicelocator_query_name_type(locator, "led_bat", ISERVICELOCATOR_TYPE_LED, (Interface **)&self->led_bat) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("battery status LED not found"));
	}

	/* Discover the piezo beeper advertised by the port, used for key-press feedback. */
	self->beeper = NULL;
	if (iservicelocator_query_name_type(locator, "beeper", ISERVICELOCATOR_TYPE_BEEPER, (Interface **)&self->beeper) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("beeper not found"));
	}

	/* Discover the inductive keypad event source advertised by the port. It is handed to the GUI
	 * window manager, which is the sole consumer of its events (the keypad delivers each event to a
	 * single listener, so the app must not listen on it in parallel). */
	self->keypad = NULL;
	if (iservicelocator_query_name_type(locator, "keypad", ISERVICELOCATOR_TYPE_EVENT, (Interface **)&self->keypad) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("keypad event source not found"));
	}

	/* Discover the power manager advertised by the port. It is handed to the GUI, which requests full
	 * power on key activity. */
	self->pm = NULL;
	if (iservicelocator_query_name_type(locator, "pm", ISERVICELOCATOR_TYPE_PM, (Interface **)&self->pm) != ISERVICELOCATOR_RET_OK) {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("power manager not found"));
	}

	/* Discover the LCD framebuffer advertised by the port and bring up the windowed UI on it. */
	self->lcd = NULL;
	if (iservicelocator_query_name_type(locator, "lcd", ISERVICELOCATOR_TYPE_FB, (Interface **)&self->lcd) == ISERVICELOCATOR_RET_OK) {
		app_setup_ui(self);
	} else {
		u_log(system_log, LOG_TYPE_ERROR, U_LOG_MODULE_PREFIX("LCD framebuffer not found"));
	}

	/* Bring up the configuration storage. Its jobs are run by the configuration load below and by proto-conf. */
	app_setup_conf(self);
	app_usb_conf_init(self);

	app_setup_sensor_source(self);

	#if defined(CONFIG_APP_HH1_PROFILE_FF14_FORCE)
		/* Pull the measurement card's values in over the backplane. */
		u_log(system_log, LOG_TYPE_INFO, U_LOG_MODULE_PREFIX("--------------- starting measurement services ----------------"));
		app_setup_backplane(self);
		app_setup_force(self);
	#endif

	xTaskCreate(app_task, "app", configMINIMAL_STACK_SIZE + 512, (void *)self, 1, &(self->task));
	if (self->task == NULL) {
		return APP_RET_FAILED;
	}

	/* Apply the stored configuration once everything is up. */
	app_load_conf(self);

	#if defined(CONFIG_APP_HH1_PROFILE_FF14_FORCE)
		/* Started after the configuration load, the coefficients of a sensor calibration certificate take
		 * precedence over the stored ones. */
		app_sensor_calibration_init(self);
	#endif

	/* Create the RemoteInterfaces exported over BLE and USB. */
	app_setup_remote(self);

	/* The device name advertised over BLE and USB is built from the hostname, which is known only after the
	 * configuration load. */
	app_setup_device_name(self);

	/* Discover the BLE device and build the GATT server on it. */
	app_ble_init(self);

	/* Export the RemoteInterfaces over USB and connect the device to the bus if enabled. */
	app_usb_init(self);

	/* Start the Wi-Fi link with the stored configuration, also after the configuration load. */
	app_wifi_init(self);

	#if defined(CONFIG_APP_HH1_BAT_LOW_NOTIFY_ENABLE)
		app_bat_low_init(self);
	#endif

	/* Mount the SD card filesystem whenever a card is inserted. */
	app_sd_init(self);

	/* The auto-start applet is configurable, launch it only once the stored configuration is applied. */
	if (self->lcd != NULL) {
		gui_launcher_autostart(&self->gui.launcher);
	}

	return APP_RET_OK;
}


app_ret_t app_free(App *self) {
	(void)self;
	return APP_RET_OK;
}
