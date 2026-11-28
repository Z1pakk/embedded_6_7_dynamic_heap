# ДЗ 6.7 - Heap і рефакторинг

ESP32-S3, PlatformIO, ESP-IDF. Запуск: `pio run -t upload -t monitor`

## Схема задач

```
temp_task (100 мс) ──┐                ┌──> report_task (2 с) ──> UART
                     ├─ mutex ─ буфери┤
hum_task  (50 мс)  ──┘                └─ копія + скидання під mutex
```

## Що зроблено

**1. Буфери без heap.** Буфери вимірів були в динамічній памʼяті, і за тиждень роботи це дало б витік і фрагментацію heap, а потім `malloc` повернув би NULL. Тепер це масиви фіксованого розміру всередині структури. `MAX_BUFFER = 50`, бо за 2 с температура дає ~20 вимірів, а вологість ~40. Лічильник змінено з `uint8_t` на `size_t`, щоб він не переповнювався на 255.

```diff
 typedef struct {
     char *name;
-    float data[20];
-    uint8_t count;
+    float data[MAX_BUFFER];
+    size_t count;
+    uint32_t dropped;
 } sensor_buf_t;
```

**2. Перевірка меж і політика повного буфера.** Раніше запис ішов за кінець масиву і псував сусідню памʼять. Тепер, якщо буфер повний, новий вимір відкидається і рахується в `dropped`, а `dropped` видно у звіті.

**3. Захист спільних даних.** Сенсори і звіт працюють з одними буферами на двох ядрах, тому без синхронізації дані рвалися або губилися. Додано статичний mutex. Сенсор пише під mutex, а звіт під mutex копіює дані та скидає лічильники, і вже потім рахує й друкує без блокування.

```diff
-    temp_buf.data[temp_buf.count] = value;
-    temp_buf.count++;
+    xSemaphoreTake(mutex_tasks, portMAX_DELAY);
+    if (temp_buf.count < MAX_BUFFER) {
+        temp_buf.data[temp_buf.count] = value;
+        temp_buf.count++;
+    } else {
+        temp_buf.dropped++;
+    }
+    xSemaphoreGive(mutex_tasks);
```

**4. Безпечний звіт.** `sprintf` міг переповнити буфер, а `printf(report)` - це format-string баг. Буфер звіту тепер статичний замість `heap_caps_malloc`. У звіт додано мінімальний free heap.

```diff
-    sprintf(report, "...", ...);
-    printf(report);
+    snprintf(report, sizeof(report), "...", ...);
+    printf("%s", report);
+    ESP_LOGI(LOGS_TAG, "minimum free heap: %d", esp_get_minimum_free_heap_size());
```

**5. Статичні задачі.** Задачі та mutex створюються без heap, через `xTaskCreateStatic` і `xSemaphoreCreateMutexStatic`.

```diff
-    xTaskCreate(temp_task, "temp", 8192, NULL, 10, NULL);
+    temp_task_handle = xTaskCreateStatic(temp_task, "temp", TEMP_TASK_STACK_SIZE, NULL,
+                                         TEMP_TASK_PRIORITY, temp_task_stack, &temp_task_buffer);
```

**6. Стабільний період.** `vTaskDelay` замінено на `vTaskDelayUntil`, щоб період не плавав. Після "зависання" сенсора вологості період починається заново, тому немає пачки вимірів, якими задача "доганяє" пропущений час.

```diff
-    vTaskDelay(pdMS_TO_TICKS(50));
+    vTaskDelayUntil(&last_wakeup, pdMS_TO_TICKS(50));
```

**7. Розміри стеків.** Стеки підібрано за `uxTaskGetStackHighWaterMark` (на ESP-IDF значення в байтах). Приклад для temp: стек був 8192, watermark 7036, тобто використано ~1156 байт. Новий стек 1420 байт.

```diff
-    temp 8192, hum 8192, report 4096
+    temp 1420, hum 1420, report 2696
```

Watermark після: temp _TODO_, hum _TODO_, report _TODO_.

## Монітор

До рефакторингу:

![до](images/monitor_before.png)

Після (free heap і min free heap не змінюються):

![після](images/monitor_after.png)
