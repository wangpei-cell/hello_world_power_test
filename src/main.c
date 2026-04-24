/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdio.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/atomic.h>

LOG_MODULE_REGISTER(power_demo, LOG_LEVEL_DBG);

BUILD_ASSERT(DT_NODE_HAS_STATUS(DT_CHOSEN(zephyr_console), okay),
	     "This demo requires zephyr,console");
BUILD_ASSERT(DT_NODE_HAS_STATUS(DT_ALIAS(sw0), okay),
	     "This demo requires a sw0 devicetree alias");

#define WORKER_A_BUSY BIT(0)
#define WORKER_B_BUSY BIT(1)

#define TIMER_SENSOR_ACTIVE BIT(0)

#define FLAG_RADIO_IDLE BIT(0)
#define FLAG_STORAGE_SYNCED BIT(1)
#define REQUIRED_SLEEP_FLAGS (FLAG_RADIO_IDLE | FLAG_STORAGE_SYNCED)

#define EVT_RECHECK_SLEEP BIT(0)
#define EVT_WAKEUP BIT(1)

#define SLEEP_ALARM_TIMEOUT K_SECONDS(10)

#define SLEEP_MANAGER_STACK_SIZE 1024
#define WORKER_STACK_SIZE 1024
#define THREAD_PRIORITY 5

K_EVENT_DEFINE(power_events);
K_SEM_DEFINE(worker_a_sem, 0, 1);
K_SEM_DEFINE(worker_b_sem, 0, 1);

static atomic_t busy_mask;
static atomic_t app_timer_mask;
static atomic_t app_flags;
static atomic_t wakeup_count;
static atomic_t sleep_armed;
static atomic_t wakeup_reason;

static const struct device *const console_uart =
	DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
static const struct gpio_dt_spec wake_button =
	GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static struct gpio_callback wake_button_cb;
static struct k_timer sleep_alarm_timer;

enum wakeup_reason {
	WAKEUP_REASON_GPIO = 1,
	WAKEUP_REASON_TIMER,
};

static void request_sleep_recheck(void)
{
	k_event_post(&power_events, EVT_RECHECK_SLEEP);
}

static void set_worker_busy(uint32_t worker_bit, bool busy)
{
	if (busy) {
		atomic_or(&busy_mask, worker_bit);
	} else {
		atomic_and(&busy_mask, ~worker_bit);
		request_sleep_recheck();
	}
}

static void set_app_timer_active(uint32_t timer_bit, bool active)
{
	if (active) {
		atomic_or(&app_timer_mask, timer_bit);
	} else {
		atomic_and(&app_timer_mask, ~timer_bit);
		request_sleep_recheck();
	}
}

static void set_app_flag(uint32_t flag_bit, bool value)
{
	if (value) {
		atomic_or(&app_flags, flag_bit);
	} else {
		atomic_and(&app_flags, ~flag_bit);
	}

	request_sleep_recheck();
}

static bool sleep_allowed_now(void)
{
	return (atomic_get(&busy_mask) == 0) &&
	       (atomic_get(&app_timer_mask) == 0) &&
	       ((atomic_get(&app_flags) & REQUIRED_SLEEP_FLAGS) == REQUIRED_SLEEP_FLAGS);
}

static void wake_button_pressed(const struct device *port,
				struct gpio_callback *cb,
				uint32_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	if (atomic_cas(&sleep_armed, 1, 0)) {
		(void)gpio_pin_interrupt_configure_dt(&wake_button, GPIO_INT_DISABLE);
		atomic_set(&wakeup_reason, WAKEUP_REASON_GPIO);
		atomic_inc(&wakeup_count);
		k_event_post(&power_events, EVT_WAKEUP);
	}
}

static void sleep_alarm_expired(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	if (atomic_cas(&sleep_armed, 1, 0)) {
		atomic_set(&wakeup_reason, WAKEUP_REASON_TIMER);
		atomic_inc(&wakeup_count);
		k_event_post(&power_events, EVT_WAKEUP);
	}
}

static int setup_wake_button(void)
{
	int err;

	if (!gpio_is_ready_dt(&wake_button)) {
		return -ENODEV;
	}

	err = gpio_pin_configure_dt(&wake_button, GPIO_INPUT);
	if (err != 0) {
		return err;
	}

	gpio_init_callback(&wake_button_cb, wake_button_pressed, BIT(wake_button.pin));

	err = gpio_add_callback(wake_button.port, &wake_button_cb);
	if (err != 0) {
		return err;
	}

	return gpio_pin_interrupt_configure_dt(&wake_button, GPIO_INT_DISABLE);
}

static void prepare_wake_sources(void)
{
	atomic_set(&wakeup_reason, 0);
	atomic_set(&sleep_armed, 1);
	k_timer_start(&sleep_alarm_timer, SLEEP_ALARM_TIMEOUT, K_NO_WAIT);
	(void)gpio_pin_interrupt_configure_dt(&wake_button, GPIO_INT_LEVEL_ACTIVE);
}

static void stop_wake_sources_after_resume(void)
{
	k_timer_stop(&sleep_alarm_timer);
	(void)gpio_pin_interrupt_configure_dt(&wake_button, GPIO_INT_DISABLE);
}

static void suspend_debug_uart(void)
{
	while (LOG_PROCESS()) {
	}

	if (device_is_ready(console_uart)) {
		(void)pm_device_action_run(console_uart, PM_DEVICE_ACTION_SUSPEND);
	}
}

static void resume_debug_uart(void)
{
	if (device_is_ready(console_uart)) {
		(void)pm_device_action_run(console_uart, PM_DEVICE_ACTION_RESUME);
	}
}

static void sleep_manager_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		k_event_wait(&power_events, EVT_RECHECK_SLEEP, true, K_FOREVER);

		if (!sleep_allowed_now()) {
			continue;
		}

		LOG_INF("all application conditions are idle, preparing sleep");
		prepare_wake_sources();
		suspend_debug_uart();

		k_event_wait(&power_events, EVT_WAKEUP, true, K_FOREVER);

		resume_debug_uart();
		stop_wake_sources_after_resume();
		LOG_INF("wakeup reason: %s, event count: %ld",
			atomic_get(&wakeup_reason) == WAKEUP_REASON_TIMER ? "timer" : "gpio",
			atomic_get(&wakeup_count));

		k_sem_give(&worker_a_sem);
		k_sem_give(&worker_b_sem);
	}
}

static void worker_a_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		k_sem_take(&worker_a_sem, K_FOREVER);

		set_worker_busy(WORKER_A_BUSY, true);
		set_app_flag(FLAG_RADIO_IDLE, false);
		LOG_INF("worker A: radio transaction");
		k_sleep(K_MSEC(700));
		set_app_flag(FLAG_RADIO_IDLE, true);
		set_worker_busy(WORKER_A_BUSY, false);
	}
}

static void worker_b_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		k_sem_take(&worker_b_sem, K_FOREVER);

		set_worker_busy(WORKER_B_BUSY, true);
		set_app_timer_active(TIMER_SENSOR_ACTIVE, true);
		set_app_flag(FLAG_STORAGE_SYNCED, false);
		LOG_INF("worker B: sensor timer and storage sync");
		k_sleep(K_SECONDS(2));
		set_app_timer_active(TIMER_SENSOR_ACTIVE, false);
		set_app_flag(FLAG_STORAGE_SYNCED, true);
		set_worker_busy(WORKER_B_BUSY, false);
	}
}

K_THREAD_DEFINE(sleep_manager_tid, SLEEP_MANAGER_STACK_SIZE,
		sleep_manager_thread, NULL, NULL, NULL,
		THREAD_PRIORITY, 0, 0);
K_THREAD_DEFINE(worker_a_tid, WORKER_STACK_SIZE,
		worker_a_thread, NULL, NULL, NULL,
		THREAD_PRIORITY, 0, 0);
K_THREAD_DEFINE(worker_b_tid, WORKER_STACK_SIZE,
		worker_b_thread, NULL, NULL, NULL,
		THREAD_PRIORITY, 0, 0);

int main(void)
{
	int err;

	printf("Power manager demo on %s\n", CONFIG_BOARD_TARGET);

	k_timer_init(&sleep_alarm_timer, sleep_alarm_expired, NULL);

	err = setup_wake_button();
	if (err != 0) {
		LOG_ERR("wake button setup failed: %d", err);
	}

	set_app_flag(FLAG_RADIO_IDLE, true);
	set_app_flag(FLAG_STORAGE_SYNCED, true);

	k_sem_give(&worker_a_sem);
	k_sem_give(&worker_b_sem);

	return 0;
}
