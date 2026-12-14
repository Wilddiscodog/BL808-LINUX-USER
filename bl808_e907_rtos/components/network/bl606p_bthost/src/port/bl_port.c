/*
 * FreeRTOS port of Bouffalo BT host OS abstraction (Longyuan bl606p_bthost).
 * Replaces AliOS/Rhino-backed bl_port.c for M1s E907.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

#include <FreeRTOS.h>
#include <task.h>
#include <semphr.h>
#include <queue.h>
#include <timers.h>

#include <zephyr.h>
#include <misc/util.h>
#include <misc/dlist.h>

#include "atomic.h"
#include "buf.h"
#include "bl_port.h"

#include <bl_sec.h>

#define BT_PORT_QUEUE_MSG_SIZE sizeof(void *)

void k_queue_init(struct k_queue *queue, int size)
{
    queue->hdl = xQueueCreate((UBaseType_t)size, BT_PORT_QUEUE_MSG_SIZE);
    configASSERT(queue->hdl != NULL);
    sys_dlist_init(&queue->poll_events);
}

void k_queue_insert(struct k_queue *queue, void *prev, void *data)
{
    (void)prev;
    BaseType_t ret = xQueueSend(queue->hdl, &data, portMAX_DELAY);
    configASSERT(ret == pdPASS);
}

void k_queue_append(struct k_queue *queue, void *data)
{
    k_queue_insert(queue, NULL, data);
}

void k_queue_insert_from_isr(struct k_queue *queue, void *prev, void *data)
{
    (void)prev;
    BaseType_t woken = pdFALSE;
    xQueueSendFromISR(queue->hdl, &data, &woken);
    portYIELD_FROM_ISR(woken);
}

void k_queue_append_from_isr(struct k_queue *queue, void *data)
{
    k_queue_insert_from_isr(queue, NULL, data);
}

void k_queue_free(struct k_queue *queue)
{
    if (queue && queue->hdl) {
        vQueueDelete(queue->hdl);
        queue->hdl = NULL;
    }
}

void k_queue_prepend(struct k_queue *queue, void *data)
{
    BaseType_t ret = xQueueSendToFront(queue->hdl, &data, portMAX_DELAY);
    configASSERT(ret == pdPASS);
}

void k_queue_append_list(struct k_queue *queue, void *head, void *tail)
{
    struct net_buf *buf_tail;
    (void)tail;

    for (buf_tail = (struct net_buf *)head; buf_tail; buf_tail = buf_tail->frags) {
        k_queue_append(queue, buf_tail);
    }
}

void *k_queue_get(struct k_queue *queue, s32_t timeout)
{
    void *msg = NULL;
    TickType_t ticks;

    if (timeout == K_FOREVER) {
        ticks = portMAX_DELAY;
    } else if (timeout == K_NO_WAIT) {
        ticks = 0;
    } else {
        ticks = pdMS_TO_TICKS(timeout);
    }

    if (xQueueReceive(queue->hdl, &msg, ticks) != pdPASS) {
        return NULL;
    }
    return msg;
}

int k_queue_is_empty(struct k_queue *queue)
{
    return (uxQueueMessagesWaiting(queue->hdl) == 0) ? 1 : 0;
}

int k_queue_get_cnt(struct k_queue *queue)
{
    return (int)uxQueueMessagesWaiting(queue->hdl);
}

int k_sem_init(struct k_sem *sem, unsigned int initial_count, unsigned int limit)
{
    if (!sem) {
        return -EINVAL;
    }
    (void)limit;
    sem->sem.hdl = xSemaphoreCreateCounting(limit ? limit : 0xffff, initial_count);
    if (!sem->sem.hdl) {
        return -ENOMEM;
    }
    sys_dlist_init(&sem->poll_events);
    return 0;
}

int k_sem_take(struct k_sem *sem, uint32_t timeout)
{
    TickType_t ticks;

    if (timeout == (uint32_t)K_FOREVER || timeout == BL_WAIT_FOREVER) {
        ticks = portMAX_DELAY;
    } else if (timeout == (uint32_t)K_NO_WAIT || timeout == BL_NO_WAIT) {
        ticks = 0;
    } else {
        ticks = pdMS_TO_TICKS(timeout);
    }
    return (xSemaphoreTake(sem->sem.hdl, ticks) == pdPASS) ? 0 : -ETIMEDOUT;
}

int k_sem_give(struct k_sem *sem)
{
    if (!sem) {
        return -EINVAL;
    }
    xSemaphoreGive(sem->sem.hdl);
    return 0;
}

int k_sem_delete(struct k_sem *sem)
{
    if (!sem || !sem->sem.hdl) {
        return -EINVAL;
    }
    vSemaphoreDelete(sem->sem.hdl);
    sem->sem.hdl = NULL;
    return 0;
}

unsigned int k_sem_count_get(struct k_sem *sem)
{
    return (unsigned int)uxSemaphoreGetCount(sem->sem.hdl);
}

void k_mutex_init(struct k_mutex *mutex)
{
    if (!mutex) {
        return;
    }
    mutex->mutex.hdl = xSemaphoreCreateMutex();
    configASSERT(mutex->mutex.hdl != NULL);
    sys_dlist_init(&mutex->poll_events);
}

int64_t k_uptime_get(void)
{
    return (int64_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

u32_t k_uptime_get_32(void)
{
    return (u32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

int k_thread_create(struct k_thread *new_thread, const char *name, size_t stack_size,
                    k_thread_entry_t entry, int prio)
{
    TaskHandle_t handle = NULL;
    BaseType_t ret;
    UBaseType_t freertos_prio;

    /* Map: higher numeric prio in BT stack ~= higher FreeRTOS priority */
    if (prio < 0) {
        prio = 0;
    }
    if (prio >= (int)configMAX_PRIORITIES) {
        prio = (int)configMAX_PRIORITIES - 1;
    }
    freertos_prio = (UBaseType_t)prio;

    ret = xTaskCreate((TaskFunction_t)entry, name, (uint16_t)(stack_size / sizeof(StackType_t)),
                      NULL, freertos_prio, &handle);
    if (ret != pdPASS || !handle) {
        printf("create ble task '%s' fail\r\n", name ? name : "?");
        return -1;
    }
    new_thread->task.hdl = handle;
    return 0;
}

void k_thread_delete(struct k_thread *new_thread)
{
    if (!new_thread || !new_thread->task.hdl) {
        return;
    }
    vTaskDelete((TaskHandle_t)new_thread->task.hdl);
    new_thread->task.hdl = NULL;
}

bool k_is_current_thread(struct k_thread *thread)
{
    if (!thread || !thread->task.hdl) {
        return false;
    }
    return (thread->task.hdl == xTaskGetCurrentTaskHandle());
}

int k_yield(void)
{
    taskYIELD();
    return 0;
}

void k_sleep(s32_t dur_ms)
{
    if (dur_ms <= 0) {
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(dur_ms));
}

unsigned int irq_lock(void)
{
    taskENTER_CRITICAL();
    return 0;
}

void irq_unlock(unsigned int key)
{
    (void)key;
    taskEXIT_CRITICAL();
}

int k_is_in_isr(void)
{
    return xPortIsInsideInterrupt();
}

typedef struct {
    TimerHandle_t handle;
    k_timer_handler_t handler;
    void *args;
} bl_frt_timer_t;

static void bl_timer_cb(TimerHandle_t xTimer)
{
    bl_frt_timer_t *t = (bl_frt_timer_t *)pvTimerGetTimerID(xTimer);
    if (t && t->handler) {
        t->handler(t, t->args);
    }
}

void k_timer_init(k_timer_t *timer, k_timer_handler_t handle, void *args)
{
    bl_frt_timer_t *t;

    configASSERT(timer != NULL);
    t = pvPortMalloc(sizeof(*t));
    configASSERT(t != NULL);
    t->handler = handle;
    t->args = args;
    t->handle = xTimerCreate("bt_tmr", pdMS_TO_TICKS(1000), pdFALSE, t, bl_timer_cb);
    configASSERT(t->handle != NULL);

    timer->handler = handle;
    timer->args = args;
    timer->timeout = 0;
    timer->start_ms = 0;
    timer->timer.hdl = t;
}

void k_timer_start(k_timer_t *timer, uint32_t timeout)
{
    bl_frt_timer_t *t;

    configASSERT(timer && timer->timer.hdl);
    t = (bl_frt_timer_t *)timer->timer.hdl;
    timer->timeout = timeout;
    timer->start_ms = (uint32_t)k_uptime_get_32();
    xTimerStop(t->handle, portMAX_DELAY);
    xTimerChangePeriod(t->handle, pdMS_TO_TICKS(timeout ? timeout : 1), portMAX_DELAY);
    xTimerStart(t->handle, portMAX_DELAY);
}

void k_timer_stop(k_timer_t *timer)
{
    bl_frt_timer_t *t;

    configASSERT(timer && timer->timer.hdl);
    t = (bl_frt_timer_t *)timer->timer.hdl;
    xTimerStop(t->handle, portMAX_DELAY);
}

void k_timer_delete(k_timer_t *timer)
{
    bl_frt_timer_t *t;

    if (!timer || !timer->timer.hdl) {
        return;
    }
    t = (bl_frt_timer_t *)timer->timer.hdl;
    xTimerDelete(t->handle, portMAX_DELAY);
    vPortFree(t);
    timer->timer.hdl = NULL;
}

long long k_now_ms(void)
{
    return (long long)k_uptime_get();
}

void k_get_random_byte_array(uint8_t *buf, size_t len)
{
    size_t i;
    for (i = 0; i < len; i++) {
        buf[i] = (uint8_t)(bl_rand() & 0xFF);
    }
}

void *k_malloc(size_t size)
{
    return pvPortMalloc(size);
}

void k_free(void *buf)
{
    vPortFree(buf);
}
