// Домашнє завдання 6.7 - рефакторинг.
//
// Метеостанція: два "сенсори" (температура і вологість) складають виміри у свої буфери,
// задача звіту раз на 2 секунди рахує середнє, мінімум і максимум, друкує звіт
// у монітор порта і очищає буфери. Сенсор вологості іноді "зависає" на кілька секунд.
//
// Код компілюється і на перший погляд працює. Подивіться на нього очима embedded-розробника:
// що станеться через годину, добу, тиждень роботи?
//
// "CHANGED:" comments mark refactored places.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_random.h"
#include "esp_system.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h" // CHANGED: mutex API

// CHANGED: one capacity constant; 2 s gives ~20 temp / ~40 hum samples, plus margin
#define MAX_BUFFER UINT8_C(50)

typedef struct {
    char *name;
    float data[MAX_BUFFER]; // CHANGED: fixed array instead of heap -> no leak/fragmentation
    size_t count;           // CHANGED: size_t, no wrap at 255
    uint32_t dropped;       // CHANGED: samples lost when buffer is full (per period)
} sensor_buf_t;

static const char *LOGS_TAG = "6_3";

// CHANGED: app_main priority while creating tasks (only affects its own core on S3)
#define PRIORITY_MAIN ((UBaseType_t)(20))

static sensor_buf_t temp_buf = { .name = "temperature", .count = 0, .dropped = 0 };
static sensor_buf_t hum_buf = { .name = "humidity", .count = 0, .dropped = 0 };

// CHANGED: static mutex protecting the shared buffers (no heap)
static SemaphoreHandle_t mutex_tasks = NULL;
static StaticSemaphore_t mutex_tasks_buffer;

// CHANGED: stack sizes in bytes, tuned by high-water mark (were 8192/8192/4096)
#define TEMP_TASK_STACK_SIZE UINT16_C(1420)
#define HUM_TASK_STACK_SIZE UINT16_C(1420)
#define REPORT_TASK_STACK_SIZE UINT16_C(2696)

// CHANGED: named priorities instead of magic numbers
#define TEMP_TASK_PRIORITY  ((UBaseType_t)(10))
#define HUM_TASK_PRIORITY ((UBaseType_t)(10))
#define REPORT_TASK_PRIORITY ((UBaseType_t)(5))

static TaskHandle_t temp_task_handle;
static TaskHandle_t hum_task_handle;
static TaskHandle_t report_task_handle;

// CHANGED: static stacks and TCBs -> tasks without heap
static StackType_t temp_task_stack[TEMP_TASK_STACK_SIZE];
static StackType_t hum_task_stack[HUM_TASK_STACK_SIZE];
static StackType_t report_task_stack[REPORT_TASK_STACK_SIZE];

static StaticTask_t temp_task_buffer;
static StaticTask_t hum_task_buffer;
static StaticTask_t report_task_buffer;

static char report[256]; // CHANGED: static instead of heap_caps_malloc

static void temp_task(void *arg)
{
    (void)arg;

    TickType_t last_wakeup = xTaskGetTickCount();

    while (1) {
        float value = 20.0 + (esp_random() % 100) / 10.0; // CHANGED: computed outside the lock

        xSemaphoreTake(mutex_tasks, portMAX_DELAY); // CHANGED: lock shared buffer
        // locked section
        {
            if (temp_buf.count < MAX_BUFFER) { // CHANGED: bounds check (was overflow)
                temp_buf.data[temp_buf.count] = value;
                temp_buf.count++;
            } else {
                temp_buf.dropped++; // buffer full: keep collected samples, count the lost one
            }
        }
        xSemaphoreGive(mutex_tasks);


        vTaskDelayUntil(&last_wakeup, pdMS_TO_TICKS(100)); // CHANGED: fixed 100 ms period, no drift
    }
}

static void hum_task(void *arg)
{
    (void)arg;

    TickType_t last_wakeup = xTaskGetTickCount();

    while (1) {
        float value = 40.0 + (esp_random() % 300) / 10.0; // CHANGED: computed outside the lock

        xSemaphoreTake(mutex_tasks, portMAX_DELAY); // CHANGED: lock shared buffer
        {
            if (hum_buf.count < MAX_BUFFER) { // CHANGED: bounds check (was overflow)
                hum_buf.data[hum_buf.count] = value;
                hum_buf.count++;
            } else {
                hum_buf.dropped++; // buffer full: keep collected samples, count the lost one
            }
        }
        xSemaphoreGive(mutex_tasks);

        if (esp_random() % 50 == 0) {
            vTaskDelay(pdMS_TO_TICKS(3000)); // сенсор "завис"
            last_wakeup = xTaskGetTickCount(); // CHANGED: restart period after stall, avoids catch-up burst
        }
        vTaskDelayUntil(&last_wakeup, pdMS_TO_TICKS(50)); // CHANGED: fixed 50 ms period, no drift
    }
}

static void report_task(void *arg)
{
    (void)arg;

    // CHANGED: local snapshot, so the lock is held only for the copy
    float copy_temp_data[MAX_BUFFER];
    size_t copy_temp_count = 0;

    float copy_hum_data[MAX_BUFFER];
    size_t copy_hum_count = 0;

    uint32_t copy_temp_dropped = 0;
    uint32_t copy_hum_dropped = 0;

    TickType_t last_wakeup = xTaskGetTickCount();

    while (1) {
        // once a 2 seconds
        vTaskDelayUntil(&last_wakeup, pdMS_TO_TICKS(2000)); // CHANGED: no period drift

        // CHANGED: copy + reset in one locked step -> no lost or torn samples
        xSemaphoreTake(mutex_tasks, portMAX_DELAY);
        {
            memcpy(copy_temp_data, temp_buf.data, sizeof(float) * temp_buf.count);
            memcpy(copy_hum_data, hum_buf.data, sizeof(float) * hum_buf.count);
            copy_temp_count = temp_buf.count;
            copy_hum_count = hum_buf.count;
            copy_temp_dropped = temp_buf.dropped;
            copy_hum_dropped = hum_buf.dropped;

            temp_buf.count = 0;
            hum_buf.count = 0;
            temp_buf.dropped = 0;
            hum_buf.dropped = 0;
        }
        xSemaphoreGive(mutex_tasks);

        // CHANGED: checks local copies (was unlocked read of shared counts)
        if (copy_temp_count == 0 || copy_hum_count == 0) {
            printf("No data yet\n");
            continue;
        }

        float t_sum = 0, t_min = 1000, t_max = -1000;
        for (size_t i = 0; i < copy_temp_count; i++) { // CHANGED: size_t index
            t_sum += copy_temp_data[i];
            if (copy_temp_data[i] < t_min) t_min = copy_temp_data[i];
            if (copy_temp_data[i] > t_max) t_max = copy_temp_data[i];
        }

        float h_sum = 0, h_min = 1000, h_max = -1000;
        for (size_t i = 0; i < copy_hum_count; i++) { // CHANGED: size_t index
            h_sum += copy_hum_data[i];
            if (copy_hum_data[i] < h_min) h_min = copy_hum_data[i];
            if (copy_hum_data[i] > h_max) h_max = copy_hum_data[i];
        }

        // CHANGED: snprintf truncates instead of overflowing; added dropped
        snprintf(report, sizeof(report), "%s: avg=%.1f min=%.1f max=%.1f n=%d dropped=%u | %s: avg=%.1f min=%.1f max=%.1f n=%d dropped=%u | free heap: %d\n",
                temp_buf.name, t_sum / copy_temp_count, t_min, t_max, copy_temp_count, (unsigned)copy_temp_dropped,
                hum_buf.name, h_sum / copy_hum_count, h_min, h_max, copy_hum_count, (unsigned)copy_hum_dropped,
                (int)esp_get_free_heap_size());

        printf("%s", report); // CHANGED: fixes format-string bug of printf(report)

        // CHANGED: stack watermarks logged once per report, not in sensor loops
        ESP_LOGI(LOGS_TAG, "temp_task stack watermark %d", uxTaskGetStackHighWaterMark(temp_task_handle));
        ESP_LOGI(LOGS_TAG, "hum_task stack watermark %d", uxTaskGetStackHighWaterMark(hum_task_handle));
        ESP_LOGI(LOGS_TAG, "report_task stack watermark %d", uxTaskGetStackHighWaterMark(NULL));

        ESP_LOGI(LOGS_TAG, "minimum free heap: %d", esp_get_minimum_free_heap_size()); // CHANGED: must stay constant
    }
}


// This func stops the program if xTaskCreate returns error
// CHANGED: xTaskCreateStatic returns a handle (NULL on failure), not pdPASS
static void check_task_created(TaskHandle_t result, const char *name) {
    if (result == NULL) {
        ESP_LOGE(LOGS_TAG, "Task '%s' was not created (not enough heap?)", name);
        abort();
    }
}

void app_main(void)
{
    mutex_tasks = xSemaphoreCreateMutexStatic(&mutex_tasks_buffer); // CHANGED: static, before tasks
    if (mutex_tasks == NULL) {
        ESP_LOGE(LOGS_TAG, "Failed to create semaphore");
        abort();
    }

    // set the main task priority to reduce switching during creating tasks
    const UBaseType_t main_prio = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, PRIORITY_MAIN);

    temp_task_handle = xTaskCreateStatic(temp_task, "temp", TEMP_TASK_STACK_SIZE, NULL, TEMP_TASK_PRIORITY, temp_task_stack, &temp_task_buffer);
    hum_task_handle = xTaskCreateStatic(hum_task, "hum", HUM_TASK_STACK_SIZE, NULL, HUM_TASK_PRIORITY, hum_task_stack, &hum_task_buffer);
    report_task_handle = xTaskCreateStatic(report_task, "report", REPORT_TASK_STACK_SIZE, NULL, REPORT_TASK_PRIORITY, report_task_stack, &report_task_buffer);

    // CHANGED: xTaskCreateStatic -> no heap for stacks/TCBs
    check_task_created(temp_task_handle, "temp");
    check_task_created(hum_task_handle, "hum");
    check_task_created(report_task_handle, "report");

    // set the main task priority back to the original value
    vTaskPrioritySet(NULL, main_prio);
}
