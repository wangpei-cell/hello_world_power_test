Power Manager Demo
##################

Overview
********

This demo shows one application-level low-power management pattern on nRF54L15
with Zephyr.

The application has multiple worker threads, but only one sleep manager thread
is responsible for deciding when the system can enter idle sleep. Worker threads
do not directly enter sleep. Instead, they publish their current state, and the
sleep manager checks whether all application conditions are ready for sleep.

The current demo has these threads:

* ``sleep_manager_thread``: central sleep control thread.
* ``worker_a_thread``: simulates a short radio transaction.
* ``worker_b_thread``: simulates a sensor timer and storage sync flow.

The current wake sources are:

* GPIO button wakeup through the ``sw0`` devicetree alias.
* A one-shot 10 second software alarm based on ``k_timer``.

The UART log backend is flushed and the console UART device is suspended before
the sleep manager waits for wakeup. After wakeup, the UART is resumed and the
wakeup reason is printed.


Thread Communication Model
**************************

This demo uses three Zephyr mechanisms for communication between threads:

* ``k_sem`` for starting worker threads.
* ``k_event`` for notifying the sleep manager that something changed or that a
  wakeup happened.
* ``atomic_t`` for shared state that can be read and updated by different
  threads and callbacks.

The worker threads do not call each other directly. They only update shared
state and notify the sleep manager. This keeps the sleep decision centralized.


Semaphores: Starting Worker Work
================================

The demo defines two semaphores:

.. code-block:: c

   K_SEM_DEFINE(worker_a_sem, 0, 1);
   K_SEM_DEFINE(worker_b_sem, 0, 1);

Each worker thread waits on its own semaphore:

.. code-block:: c

   k_sem_take(&worker_a_sem, K_FOREVER);
   k_sem_take(&worker_b_sem, K_FOREVER);

When ``main()`` starts the first round of work, it gives both semaphores:

.. code-block:: c

   k_sem_give(&worker_a_sem);
   k_sem_give(&worker_b_sem);

After the sleep manager wakes up from a sleep cycle, it gives the same
semaphores again:

.. code-block:: c

   k_sem_give(&worker_a_sem);
   k_sem_give(&worker_b_sem);

So in this demo, ``k_sem`` is used as a start signal for worker threads. It is
not used to decide whether sleep is allowed.


Events: Notifying the Sleep Manager
===================================

The sleep manager waits on one global event object:

.. code-block:: c

   K_EVENT_DEFINE(power_events);

There are two event bits:

.. code-block:: c

   #define EVT_RECHECK_SLEEP BIT(0)
   #define EVT_WAKEUP        BIT(1)

``EVT_RECHECK_SLEEP`` means that some application state changed and the sleep
manager should check again whether sleep is allowed.

It is posted by ``request_sleep_recheck()``:

.. code-block:: c

   static void request_sleep_recheck(void)
   {
       k_event_post(&power_events, EVT_RECHECK_SLEEP);
   }

The sleep manager waits for this event:

.. code-block:: c

   k_event_wait(&power_events, EVT_RECHECK_SLEEP, true, K_FOREVER);

After receiving it, the sleep manager calls ``sleep_allowed_now()``. If the
application is not ready, the sleep manager goes back to waiting.

``EVT_WAKEUP`` means that a configured wake source has fired. It can be posted
from the GPIO callback or from the 10 second timer callback:

.. code-block:: c

   k_event_post(&power_events, EVT_WAKEUP);

The sleep manager waits for this event after it has prepared the wake sources
and suspended the debug UART:

.. code-block:: c

   k_event_wait(&power_events, EVT_WAKEUP, true, K_FOREVER);


Atomic State: Publishing Application Conditions
===============================================

The sleep manager needs to know whether the application is idle. The current
demo publishes this through atomic bitmasks:

.. code-block:: c

   static atomic_t busy_mask;
   static atomic_t app_timer_mask;
   static atomic_t app_flags;

``busy_mask`` records which worker is still busy:

.. code-block:: c

   #define WORKER_A_BUSY BIT(0)
   #define WORKER_B_BUSY BIT(1)

``app_timer_mask`` records which application timer is still considered active:

.. code-block:: c

   #define TIMER_SENSOR_ACTIVE BIT(0)

``app_flags`` records application-level conditions that must be true before
sleep is allowed:

.. code-block:: c

   #define FLAG_RADIO_IDLE       BIT(0)
   #define FLAG_STORAGE_SYNCED   BIT(1)
   #define REQUIRED_SLEEP_FLAGS  (FLAG_RADIO_IDLE | FLAG_STORAGE_SYNCED)

The sleep manager allows sleep only when all of these are true:

.. code-block:: c

   static bool sleep_allowed_now(void)
   {
       return (atomic_get(&busy_mask) == 0) &&
              (atomic_get(&app_timer_mask) == 0) &&
              ((atomic_get(&app_flags) & REQUIRED_SLEEP_FLAGS) ==
               REQUIRED_SLEEP_FLAGS);
   }

This means:

* No worker thread is busy.
* No application timer is active.
* Required application flags are all in the sleep-ready state.

The atomic variables are also used for wakeup bookkeeping:

.. code-block:: c

   static atomic_t wakeup_count;
   static atomic_t sleep_armed;
   static atomic_t wakeup_reason;

``sleep_armed`` is important for the GPIO level interrupt path. The GPIO wake
uses ``GPIO_INT_LEVEL_ACTIVE`` so that the hardware can use the low-power
SENSE/PORT event path. A level interrupt can remain asserted while the button is
held. Without a guard, the callback could count the same physical press many
times. The demo uses ``atomic_cas(&sleep_armed, 1, 0)`` so only the first wake
event in one sleep cycle is accepted.


Sleep and Wake Flow
*******************

The overall flow is:

.. code-block:: text

   main()
     |
     | give worker_a_sem and worker_b_sem
     v
   worker A / worker B start one work round
     |
     | set busy/timer/flag state with atomic variables
     | do simulated work
     | clear busy/timer/flag state
     | post EVT_RECHECK_SLEEP
     v
   sleep_manager_thread
     |
     | wait for EVT_RECHECK_SLEEP
     | call sleep_allowed_now()
     |
     | if not ready:
     |   wait again
     |
     | if ready:
     |   prepare GPIO wake source
     |   start one-shot 10 second timer
     |   flush logs
     |   suspend console UART
     |   wait for EVT_WAKEUP
     v
   GPIO callback or 10 second timer callback
     |
     | set wakeup_reason
     | increment wakeup_count
     | post EVT_WAKEUP
     v
   sleep_manager_thread
     |
     | resume console UART
     | stop 10 second timer
     | disable GPIO interrupt
     | print wakeup reason and count
     | give worker semaphores again


GPIO Wakeup Notes
*****************

The demo configures the button interrupt as:

.. code-block:: c

   gpio_pin_interrupt_configure_dt(&wake_button, GPIO_INT_LEVEL_ACTIVE);

This is intentional for low-power testing. On Nordic devices, using the GPIO
SENSE/PORT event path is much lower power than keeping a dedicated GPIOTE IN
event active. Edge-triggered GPIO interrupt configurations may force the higher
power GPIOTE IN event path depending on the driver and SoC configuration.

Because the interrupt is level-triggered, the callback disables the interrupt
after accepting one wake event:

.. code-block:: c

   if (atomic_cas(&sleep_armed, 1, 0)) {
       gpio_pin_interrupt_configure_dt(&wake_button, GPIO_INT_DISABLE);
       ...
   }

This prevents one long button press from producing a large wakeup count in the
same sleep cycle.


10 Second Timer Wakeup
**********************

The 10 second wakeup is implemented with a one-shot ``k_timer``:

.. code-block:: c

   #define SLEEP_ALARM_TIMEOUT K_SECONDS(10)

   static struct k_timer sleep_alarm_timer;

The timer is started only when the sleep manager is about to wait for wakeup:

.. code-block:: c

   k_timer_start(&sleep_alarm_timer, SLEEP_ALARM_TIMEOUT, K_NO_WAIT);

It is stopped after resume:

.. code-block:: c

   k_timer_stop(&sleep_alarm_timer);

So the timer is not used as a periodic application workload. It is only a wake
source for the current sleep cycle.


UART Log and Power
******************

The project enables UART logging:

.. code-block:: kconfig

   CONFIG_LOG=y
   CONFIG_CONSOLE=y
   CONFIG_LOG_BACKEND_UART=y
   CONFIG_LOG_MODE_IMMEDIATE=y

Before waiting for wakeup, the demo flushes pending logs and suspends the
console UART device:

.. code-block:: c

   while (LOG_PROCESS()) {
   }

   pm_device_action_run(console_uart, PM_DEVICE_ACTION_SUSPEND);

After wakeup, the sleep manager resumes the UART and prints the wakeup result:

.. code-block:: c

   pm_device_action_run(console_uart, PM_DEVICE_ACTION_RESUME);

This keeps logs available for debugging while avoiding the UART staying active
during the low-power sleep window.

Expected Log Pattern
********************

A typical log sequence is:

.. code-block:: console

   Power manager demo on nrf54l15dk/nrf54l15/cpuapp
   worker A: radio transaction
   worker B: sensor timer and storage sync
   all application conditions are idle, preparing sleep
   wakeup reason: timer, event count: 1
   worker A: radio transaction
   worker B: sensor timer and storage sync

If the button is pressed before the 10 second timer expires, the wakeup reason
should be ``gpio`` instead of ``timer``.

Measured Test Log
=================

The following log was captured on ``nrf54l15dk/nrf54l15/cpuapp`` with nRF
Connect SDK v3.2.1. In this run, the first wakeup is caused by GPIO at about
4 seconds, and the following wakeups are caused by the 10 second timer.

.. code-block:: console

   *** Booting nRF Connect SDK v3.2.1-d8887f6f32df ***
   *** Using Zephyr OS v4.2.99-ec78104f1569 ***
   Power manager demo on nrf54l15dk/nrf54l15/cpuapp
   [00:00:00.014,925] <inf> power_demo: worker A: radio transaction
   [00:00:00.021,305] <inf> power_demo: worker B: sensor timer and storage sync
   [00:00:02.028,844] <inf> power_demo: all application conditions are idle, preparing sleep
   [00:00:04.082,699] <inf> power_demo: wakeup reason: gpio, event count: 1
   [00:00:04.089,755] <inf> power_demo: worker A: radio transaction
   [00:00:04.096,159] <inf> power_demo: worker B: sensor timer and storage sync
   [00:00:06.103,698] <inf> power_demo: all application conditions are idle, preparing sleep
   [00:00:16.112,287] <inf> power_demo: wakeup reason: timer, event count: 2
   [00:00:16.119,427] <inf> power_demo: worker A: radio transaction
   [00:00:16.125,831] <inf> power_demo: worker B: sensor timer and storage sync
   [00:00:18.133,338] <inf> power_demo: all application conditions are idle, preparing sleep
   [00:00:28.141,921] <inf> power_demo: wakeup reason: timer, event count: 3
   [00:00:28.149,064] <inf> power_demo: worker A: radio transaction
   [00:00:28.155,470] <inf> power_demo: worker B: sensor timer and storage sync
   [00:00:30.162,976] <inf> power_demo: all application conditions are idle, preparing sleep
   [00:00:40.171,532] <inf> power_demo: wakeup reason: timer, event count: 4
   [00:00:40.178,676] <inf> power_demo: worker A: radio transaction
   [00:00:40.185,082] <inf> power_demo: worker B: sensor timer and storage sync

The time difference between ``all application conditions are idle, preparing
sleep`` and ``wakeup reason: timer`` is about 10 seconds, which confirms that
the one-shot sleep alarm is working as expected.


中文说明
********

这个 demo 演示的是一种应用层低功耗管理方式：系统里可以有多个业务线程，
但只有一个 ``sleep_manager_thread`` 负责统一判断是否可以进入 idle sleep。
业务线程不直接调用睡眠接口，而是把自己的状态发布出来，由 sleep manager
集中决策。

当前 demo 有三个线程：

* ``sleep_manager_thread``：统一做低功耗管控。
* ``worker_a_thread``：模拟一次较短的 radio 业务。
* ``worker_b_thread``：模拟 sensor timer 和 storage sync 业务。

当前有两个唤醒源：

* ``sw0`` 按键 GPIO 唤醒。
* 10 秒一次的 ``k_timer`` 软件定时唤醒。

进入等待唤醒前，demo 会先把 log flush 完，然后 suspend console UART，避免
UART 在 sleep 窗口里保持工作导致功耗偏高。唤醒后再 resume UART 并打印
唤醒原因。


线程之间怎么通信
================

当前 demo 不是只有信号量，而是用了三类机制：

* ``k_sem``：用于启动 worker 线程开始一轮业务。
* ``k_event``：用于通知 sleep manager 重新检查睡眠条件，或者通知已经唤醒。
* ``atomic_t``：用于保存多个线程和 callback 之间共享的状态。

``k_sem`` 只负责启动 worker。比如 ``main()`` 或 sleep manager 唤醒后会调用：

.. code-block:: c

   k_sem_give(&worker_a_sem);
   k_sem_give(&worker_b_sem);

worker 线程内部一直阻塞等待自己的 semaphore：

.. code-block:: c

   k_sem_take(&worker_a_sem, K_FOREVER);

所以 semaphore 在这里相当于“开始做一轮任务”的触发信号。

``k_event`` 负责通知 sleep manager。当前有两个 event bit：

.. code-block:: c

   #define EVT_RECHECK_SLEEP BIT(0)
   #define EVT_WAKEUP        BIT(1)

``EVT_RECHECK_SLEEP`` 表示业务状态变了，sleep manager 需要重新判断是否可以睡。
``EVT_WAKEUP`` 表示 GPIO 或 10 秒 timer 已经触发唤醒。

``atomic_t`` 负责保存共享状态：

.. code-block:: c

   static atomic_t busy_mask;
   static atomic_t app_timer_mask;
   static atomic_t app_flags;
   static atomic_t wakeup_count;
   static atomic_t sleep_armed;
   static atomic_t wakeup_reason;

其中：

* ``busy_mask`` 表示哪些 worker 还在忙。
* ``app_timer_mask`` 表示哪些业务 timer 还没有停止。
* ``app_flags`` 表示业务条件是否满足，例如 radio 是否 idle、storage 是否同步完成。
* ``wakeup_count`` 记录唤醒次数。
* ``sleep_armed`` 防止电平中断在一次 sleep 周期里重复计数。
* ``wakeup_reason`` 记录本次是 GPIO 唤醒还是 timer 唤醒。


睡眠判断条件
============

sleep manager 通过 ``sleep_allowed_now()`` 判断是否允许睡眠：

.. code-block:: c

   static bool sleep_allowed_now(void)
   {
       return (atomic_get(&busy_mask) == 0) &&
              (atomic_get(&app_timer_mask) == 0) &&
              ((atomic_get(&app_flags) & REQUIRED_SLEEP_FLAGS) ==
               REQUIRED_SLEEP_FLAGS);
   }

也就是说，只有同时满足下面三个条件才会准备 sleep：

* 所有 worker 都已经空闲。
* 所有需要停止的业务 timer 都已经停止。
* 所有必须满足的业务 flag 都是正确状态。


GPIO 唤醒和功耗
===============

demo 使用：

.. code-block:: c

   gpio_pin_interrupt_configure_dt(&wake_button, GPIO_INT_LEVEL_ACTIVE);

这里使用电平触发是为了走 Nordic GPIO SENSE/PORT 事件路径。这个路径适合低功耗
唤醒测试。相比之下，GPIOTE IN event 通常会带来更高的电流。

因为电平触发在按键保持 active 时会一直成立，所以 callback 里用了
``sleep_armed`` 做保护：

.. code-block:: c

   if (atomic_cas(&sleep_armed, 1, 0)) {
       gpio_pin_interrupt_configure_dt(&wake_button, GPIO_INT_DISABLE);
       atomic_set(&wakeup_reason, WAKEUP_REASON_GPIO);
       atomic_inc(&wakeup_count);
       k_event_post(&power_events, EVT_WAKEUP);
   }

这样一次 sleep 周期里只接受第一个 wakeup event，避免出现一次按键导致
``wakeup_count`` 变成几万的情况。


10 秒唤醒
=========

10 秒唤醒用的是 one-shot ``k_timer``：

.. code-block:: c

   #define SLEEP_ALARM_TIMEOUT K_SECONDS(10)

只有 sleep manager 准备进入等待唤醒前才启动它：

.. code-block:: c

   k_timer_start(&sleep_alarm_timer, SLEEP_ALARM_TIMEOUT, K_NO_WAIT);

唤醒后会停止它：

.. code-block:: c

   k_timer_stop(&sleep_alarm_timer);

所以它不是一直运行的周期性业务 timer，而是每个 sleep 周期里的一个 10 秒唤醒源。


实测 log 说明
=============

下面这段实测 log 中，第一次在 ``00:00:04`` 左右是 GPIO 唤醒，后面几次都是
10 秒 timer 唤醒：

.. code-block:: console

   [00:00:02.028,844] <inf> power_demo: all application conditions are idle, preparing sleep
   [00:00:04.082,699] <inf> power_demo: wakeup reason: gpio, event count: 1
   [00:00:06.103,698] <inf> power_demo: all application conditions are idle, preparing sleep
   [00:00:16.112,287] <inf> power_demo: wakeup reason: timer, event count: 2
   [00:00:18.133,338] <inf> power_demo: all application conditions are idle, preparing sleep
   [00:00:28.141,921] <inf> power_demo: wakeup reason: timer, event count: 3
   [00:00:30.162,976] <inf> power_demo: all application conditions are idle, preparing sleep
   [00:00:40.171,532] <inf> power_demo: wakeup reason: timer, event count: 4

从 ``preparing sleep`` 到 ``wakeup reason: timer`` 的间隔大约是 10 秒，说明
10 秒 one-shot wakeup 已经生效。


Build
*****

Example build command for nRF54L15 DK:

.. code-block:: console

   west build -b nrf54l15dk/nrf54l15/cpuapp -p always .

The generated merged hex file is normally available at:

.. code-block:: text

   build/merged.hex
