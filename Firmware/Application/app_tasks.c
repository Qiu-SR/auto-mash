#include "app_tasks.h"

#include <stdio.h>
#include <string.h>

#include "FreeRTOS.h"
#include "queue.h"
#include "semphr.h"
#include "task.h"

#include "app_config.h"
#include "bsp.h"
#include "flash_log.h"
#include "lcd1602.h"
#include "washer_ui.h"
#include "measurement_scale.h"
#include "washer_control.h"
#include "washer_plant.h"
#include "washer_types.h"

typedef struct
{
    SensorInput_t sensor;
    PlantState_t plant;
    UiSnapshot_t ui;
    LogRecord_t lastLog;
} SharedState_t;

static SharedState_t s_shared;
static xSemaphoreHandle s_sharedMutex;
static xSemaphoreHandle s_displayWake;
/* 12-05 分片发送试验实测比连续发送更慢（同一页面 70ms 对 53ms 仿真时间），
 * 因此默认恢复连续发送；串口 f 仍可切到分片用于对照。 */
static volatile uint8_t s_chunkedDisplay = 0U;
static volatile uint32_t s_displayPaintMs;
static volatile uint32_t s_displayMaxPaintMs;
static xQueueHandle s_sensorQueue;
static xQueueHandle s_actuatorQueue;
static xQueueHandle s_eventQueue;
static volatile uint32_t s_uptimeMs;
static xQueueHandle s_commandQueue;
static xTaskHandle s_taskHandles[6];
static const char *const s_taskNames[6] =
    {"safety", "control", "plant", "input", "display", "logger"};
static LogRecord_t s_logReadback[LOG_MAX_RECORDS];
static uint8_t s_stream;
/* 0～2 表示固定显示对应页面，3 表示自动轮换页面。 */
static volatile uint8_t s_lcdSelection = 0U;
static volatile uint8_t s_pageArmed;
static volatile uint8_t s_pageReleaseTicks;
static volatile uint8_t s_pageRequestPending;
static volatile portTickType s_pageRequestTick;
static volatile uint32_t s_pageLatencyMs;
static volatile uint32_t s_pageMaxLatencyMs;
static volatile uint8_t s_displayBenchRequest;

/* 在首次按下沿选页；按键稳定释放后才允许下一次翻页。 */
void App_PagePressedIrq(void)
{
    portBASE_TYPE higherPriorityTaskWoken = pdFALSE;
    if (s_pageArmed != 0U)
    {
        s_pageArmed = 0U;
        s_pageReleaseTicks = 0U;
        s_lcdSelection = s_lcdSelection < WASHER_UI_PAGES ?
            (uint8_t)((s_lcdSelection + 1U) % WASHER_UI_PAGES) : 0U;
        s_pageRequestTick = xTaskGetTickCountFromISR();
        s_pageRequestPending = 1U;
        (void)xSemaphoreGiveFromISR(s_displayWake, &higherPriorityTaskWoken);
        portEND_SWITCHING_ISR(higherPriorityTaskWoken);
    }
}

/* 仅在释放端消抖，首次按下不等待扫描计数。调用方在临界区内执行。 */
static void Page_UpdateRelease(uint8_t raw)
{
    if ((raw & 8U) == 0U)
    {
        if (s_pageReleaseTicks < 3U)++s_pageReleaseTicks;
        if (s_pageReleaseTicks >= 3U && s_pageArmed == 0U)
        {
            s_pageArmed = 1U;
            EXTI->PR = 8U;
            NVIC_ClearPendingIRQ(EXTI3_IRQn);
            EXTI->IMR |= 8U;
            NVIC_EnableIRQ(EXTI3_IRQn);
        }
    }
    else s_pageReleaseTicks = 0U;
}
typedef struct
{
    char key;
    uint8_t faultMask;
} CommandReceipt_t;
static xQueueHandle s_receiptQueue;
static volatile uint32_t s_receiptDropped;
static volatile uint32_t s_taskLoops[6];
static volatile portTickType s_taskLastTick[6];

/* 记录任务循环次数和最近活动时刻，供串口诊断查询。 */
static void TaskHeartbeat(uint8_t index)
{
    s_taskLastTick[index] = xTaskGetTickCount();
    ++s_taskLoops[index];
}


/* 逐字节复制共享快照，避免本机单片机仿真模型的多字传输导致数据错位。 */
static void CopySnapshot(void *destination, const void *source, size_t size)
{
    volatile unsigned char *out = destination;
    const volatile unsigned char *in = source;
    while (size-- != 0U)
        *out++ = *in++;
}

/* 判断当前流程是否需要执行门安全联锁。 */
static uint8_t StateNeedsDoorInterlock(WashingState_t state)
{
    return (state >= WSTATE_LOCKING && state <= WSTATE_FINISH_STOP &&
            state != WSTATE_FAULT)
               ? 1U
               : 0U;
}

/* 读取共享传感器、对象状态、界面和日志快照。 */
static void Shared_Get(SharedState_t *copy)
{
    if (xSemaphoreTake(s_sharedMutex, 20U / portTICK_RATE_MS) == pdTRUE)
    {
        CopySnapshot(copy, &s_shared, sizeof(*copy));
        xSemaphoreGive(s_sharedMutex);
    }
    else
    {
        CopySnapshot(copy, &s_shared, sizeof(*copy));
    }
}

static void Shared_SetSensor(const SensorInput_t *sensor)
{
    if (xSemaphoreTake(s_sharedMutex, 20U / portTICK_RATE_MS) == pdTRUE)
    {
        CopySnapshot(&s_shared.sensor, sensor, sizeof(s_shared.sensor));
        xSemaphoreGive(s_sharedMutex);
    }
}

static void Shared_SetPlant(const PlantState_t *plant)
{
    if (xSemaphoreTake(s_sharedMutex, 20U / portTICK_RATE_MS) == pdTRUE)
    {
        CopySnapshot(&s_shared.plant, plant, sizeof(s_shared.plant));
        xSemaphoreGive(s_sharedMutex);
    }
}

static void Shared_SetUi(const UiSnapshot_t *ui)
{
    if (xSemaphoreTake(s_sharedMutex, 20U / portTICK_RATE_MS) == pdTRUE)
    {
        CopySnapshot(&s_shared.ui, ui, sizeof(s_shared.ui));
        xSemaphoreGive(s_sharedMutex);
    }
}

static void Shared_SetLastLog(const LogRecord_t *record)
{
    if (xSemaphoreTake(s_sharedMutex, 20U / portTICK_RATE_MS) == pdTRUE)
    {
        CopySnapshot(&s_shared.lastLog, record, sizeof(s_shared.lastLog));
        xSemaphoreGive(s_sharedMutex);
    }
}

/* 把任务事件转换为定长的 Flash 日志记录。 */
static void BuildLogRecord(const EventMessage_t *message, LogRecord_t *record)
{
    memset(record, 0, sizeof(*record));
    record->timestampSec = message->timestampSec;
    record->waterMl = message->waterMl;
    record->waterTempDeciC = message->waterTempDeciC;
    record->drumRpm = message->drumRpm;
    record->magic = LOG_RECORD_MAGIC;
    record->state = (uint8_t)message->state;
    record->fault = (uint8_t)message->fault;
    record->program = (uint8_t)message->program;
    record->event = (uint8_t)message->event;
}

/* 安全任务：周期检查急停、开门和超温条件，并触发安全输出。 */
static void SafetyTask(void *argument)
{
    portTickType lastWake = xTaskGetTickCount();
    SharedState_t shared;

    (void)argument;
    for (;;)
    {
        TaskHeartbeat(0U);
        Shared_Get(&shared);

        if ((shared.sensor.buttonMask & 0x04U) != 0U &&
            Control_IsActive() != 0U && shared.ui.selfTest == 0U)
        {
            Control_ForceFault(FAULT_EMERGENCY_STOP);
            BSP_EmergencySafe();
        }

        if (StateNeedsDoorInterlock(shared.ui.state) != 0U &&
            shared.sensor.doorOpen != 0U)
        {
            Control_ForceFault(FAULT_DOOR_OPEN);
            BSP_EmergencySafe();
        }

        if (shared.plant.waterTempDeciC > 850U)
        {
            Control_ForceFault(FAULT_OVER_TEMPERATURE);
            BSP_EmergencySafe();
        }

        vTaskDelayUntil(&lastWake, MS_TO_TICKS(SAFETY_PERIOD_MS));
    }
}

/* 输入任务：按键消抖、采集重量和污浊度，并把串口命令转换为控制输入。 */
static void InputTask(void *argument)
{
    portTickType lastWake = xTaskGetTickCount();
    uint8_t stable = 0U;
    uint8_t debounce[4];
    uint8_t index;
    uint8_t counter = 4U;
    uint8_t stopHoldTicks = 0U;
    uint8_t remoteRelease = 0U;
    uint8_t remoteKey;
    char serialCommand;
    CommandReceipt_t receipt;
    SensorInput_t sensor;
    uint16_t load = 0U;
    uint16_t soil = 0U;

    (void)argument;
    memset(debounce, 0, sizeof(debounce));
    memset(&sensor, 0, sizeof(sensor));
    /* PA3 接 EXTI3；中断优先级13，允许调用 FreeRTOS 的 FromISR 接口。 */
    AFIO->EXTICR[0] &= ~0xF000U;
    EXTI->FTSR |= 8U;
    EXTI->RTSR &= ~8U;
    EXTI->PR = 8U;
    s_pageArmed = 1U;
    NVIC_SetPriority(EXTI3_IRQn, 13U);
    EXTI->IMR |= 8U;
    NVIC_EnableIRQ(EXTI3_IRQn);

    for (;;)
    {
        uint8_t raw = BSP_ReadButtonMask();
        TaskHeartbeat(3U);

        for (index = 0U; index < 3U; ++index)
        {
            uint8_t bit = (uint8_t)(1U << index);
            if ((raw & bit) != 0U)
            {
                if (debounce[index] < 5U)
                    ++debounce[index];
            }
            else
            {
                if (debounce[index] > 0U)
                    --debounce[index];
            }

            if (debounce[index] >= 3U)
                stable |= bit;
            else if (debounce[index] == 0U)
                stable &= (uint8_t)~bit;
        }
        taskENTER_CRITICAL();
        Page_UpdateRelease(raw);
        taskEXIT_CRITICAL();
        sensor.buttonMask = stable;
        sensor.doorOpen = BSP_ReadDoorOpen();
        if ((stable & 0x04U) != 0U)
        {
            if (stopHoldTicks < 100U)
                ++stopHoldTicks;
        }
        else
        {
            stopHoldTicks = 0U;
        }
        sensor.selfTestRequested = stopHoldTicks >= 75U ? 1U : 0U;
        /* 每次扫描处理一条串口命令，下次扫描释放虚拟按键，确保控制器能检测到新的按下沿。 */
        remoteKey = 0U;
        if (remoteRelease != 0U)
            remoteRelease = 0U;
        else if (xQueueReceive(s_commandQueue, &serialCommand, 0) == pdTRUE)
        {
            remoteRelease = 1U;
            switch (serialCommand)
            {
            case 'm': remoteKey = 1U; break;
            case 's': remoteKey = 2U; break;
            case 'x':
                Control_ForceFault(FAULT_EMERGENCY_STOP);
                BSP_EmergencySafe();
                break;
            case 't': sensor.selfTestRequested = 1U; break;
            case 'i':
                Plant_SetFaultMask(Plant_GetFaultMask() ^ PLANT_FAULT_INLET);
                break;
            case 'd':
                Plant_SetFaultMask(Plant_GetFaultMask() ^ PLANT_FAULT_DRAIN);
                break;
            case 'b':
                Plant_SetFaultMask(Plant_GetFaultMask() ^ PLANT_FAULT_IMBALANCE);
                break;
            case 'h': Control_ForceFault(FAULT_OVER_TEMPERATURE); break;
            case 'c': Plant_SetFaultMask(0U); break;
            default: break;
            }
            receipt.key = serialCommand;
            receipt.faultMask = Plant_GetFaultMask();
            if (xQueueSend(s_receiptQueue, &receipt, 0) != pdTRUE)
                ++s_receiptDropped;
        }
        sensor.buttonMask |= remoteKey;


        ++counter;
        if (counter >= 5U)
        {
            counter = 0U;
            load = BSP_ReadLoadPermille();
            soil = BSP_ReadSoilPermille();
        }
        sensor.loadPermille = load;
        sensor.soilPermille = soil;

        Shared_SetSensor(&sensor);
        (void)xQueueSend(s_sensorQueue, &sensor, 0);

        vTaskDelayUntil(&lastWake, MS_TO_TICKS(INPUT_PERIOD_MS));
    }
}

/* 控制任务：执行洗衣状态机，更新执行器、界面和事件队列。 */
static void ControlTask(void *argument)
{
    portTickType lastWake = xTaskGetTickCount();
    SensorInput_t sensor;
    SensorInput_t incoming;
    SharedState_t shared;
    PlantState_t plant;
    ActuatorCommand_t command;
    UiSnapshot_t ui;
    EventMessage_t eventMessage;
    uint8_t eventCode;
    uint32_t displayKey = 0xFFFFFFFFUL;
    uint32_t newDisplayKey;

    (void)argument;
    memset(&sensor, 0, sizeof(sensor));
    memset(&ui, 0, sizeof(ui));

    for (;;)
    {
        TaskHeartbeat(1U);
        while (xQueueReceive(s_sensorQueue, &incoming, 0) == pdTRUE)
        {
            CopySnapshot(&sensor, &incoming, sizeof(sensor));
        }

        Shared_Get(&shared);
        CopySnapshot(&plant, &shared.plant, sizeof(plant));

        Control_Update(&sensor, &plant, sensor.buttonMask, &command, &ui,
                       &eventCode);
        BSP_ApplyActuators(&command);
        (void)xQueueSend(s_actuatorQueue, &command, 0);
        Shared_SetUi(&ui);
        /* 阶段、程序、暂停或故障变化时立即通知显示，不依赖定时轮询。 */
        newDisplayKey = (uint32_t)ui.state | ((uint32_t)ui.program << 8) |
            ((uint32_t)ui.fault << 12) | ((uint32_t)ui.paused << 20) |
            ((uint32_t)ui.cycleComplete << 21) | ((uint32_t)ui.selfTest << 22);
        if (newDisplayKey != displayKey)
        {
            displayKey = newDisplayKey;
            (void)xSemaphoreGive(s_displayWake);
        }

        if (eventCode != 0U)
        {
            eventMessage.timestampSec = s_uptimeMs / 1000U;
            eventMessage.waterMl = plant.waterMl;
            eventMessage.waterTempDeciC = plant.waterTempDeciC;
            eventMessage.drumRpm = plant.drumRpm;
            eventMessage.state = ui.state;
            eventMessage.fault = ui.fault;
            eventMessage.program = ui.program;
            eventMessage.event = (LogEvent_t)eventCode;
            (void)xQueueSend(s_eventQueue, &eventMessage, 0);
        }

        s_uptimeMs += CONTROL_PERIOD_MS;
        vTaskDelayUntil(&lastWake, MS_TO_TICKS(CONTROL_PERIOD_MS));
    }
}

/* 对象模型任务：根据执行器命令推进水量、温度、转速等仿真状态。 */
static void PlantTask(void *argument)
{
    portTickType lastWake = xTaskGetTickCount();
    ActuatorCommand_t command;
    ActuatorCommand_t incoming;
    SharedState_t shared;
    PlantState_t plant;
    uint8_t cycleStartPending;

    (void)argument;
    memset(&command, 0, sizeof(command));
    cycleStartPending = 0U;

    for (;;)
    {
        TaskHeartbeat(2U);
        while (xQueueReceive(s_actuatorQueue, &incoming, 0) == pdTRUE)
        {
            cycleStartPending |= incoming.cycleStart;
            CopySnapshot(&command, &incoming, sizeof(command));
        }
        command.cycleStart = cycleStartPending;

        Shared_Get(&shared);
        Plant_Update(&command, shared.sensor.loadPermille,
                     shared.sensor.soilPermille, PLANT_PERIOD_MS);
        cycleStartPending = 0U;
        CopySnapshot(&plant, Plant_GetState(), sizeof(plant));
        Shared_SetPlant(&plant);

        vTaskDelayUntil(&lastWake, MS_TO_TICKS(PLANT_PERIOD_MS));
    }
}

/* 中文名称表与界面排版已移到 washer_ui.c，本文件只保留任务与调度。 */

/* 在完整I2C事务结束后等待一个系统节拍，让串口等低优先级任务运行。
 * 仅由显示任务调用；启动清屏期间尚未注册此回调。 */
static void Display_TransferYield(void)
{
    vTaskDelay(1);
}

/* 串口 q 触发的翻页耗时基准：连续换页固定次数，只统计仿真节拍。
 * 仿真节拍不等于墙钟；同一次运行用秒表量总时长即可折算单次实际耗时。 */
#define DISPLAY_BENCH_FRAMES 20U
static void Display_Benchmark(const SharedState_t *shared)
{
    uint8_t frame;
    portTickType started;
    uint8_t chunked = s_chunkedDisplay;

    LCD_SetTransferYield(chunked != 0U ? Display_TransferYield : 0);
    started = xTaskGetTickCount();
    for (frame = 0U; frame < DISPLAY_BENCH_FRAMES; ++frame)
        WasherUi_RenderPage(&shared->ui, (uint8_t)(frame % WASHER_UI_PAGES), 1U);
    UART1_Printf("PAGE_BENCH frames=%u sim_ms=%lu mode=%s\r\n",
                 (unsigned)DISPLAY_BENCH_FRAMES,
                 (unsigned long)((portTickType)(xTaskGetTickCount() - started) * portTICK_RATE_MS),
                 chunked != 0U ? "chunked" : "continuous");
}

/* 仅优化显示任务，保留其他任务及快照访问的既有编译设置。 */
#ifdef __CC_ARM
#pragma push
#pragma O2
#endif
static void DisplayTask(void *argument)
{
    portTickType pageChanged = xTaskGetTickCount();
    portTickType curveTick = xTaskGetTickCount();
    portTickType paintStarted;
    uint8_t page = 0U;
    uint8_t previousSelection = WASHER_UI_PAGES;
    SharedState_t shared;
    uint32_t visualKey;
    uint32_t previousVisualKey = 0xFFFFFFFFUL;

    /* OLED 已在硬件初始化时清屏，不再重复传输整屏。 */
    (void)argument;
    WasherUi_Reset();

    for (;;)
    {
        uint8_t selection;
        uint8_t pageRequest;
        portTickType requestedAt;
        taskENTER_CRITICAL();
        selection = s_lcdSelection;
        pageRequest = s_pageRequestPending;
        requestedAt = s_pageRequestTick;
        s_pageRequestPending = 0U;
        taskEXIT_CRITICAL();
        TaskHeartbeat(4U);
        Shared_Get(&shared);

        /* 串口 q 排队一次翻页耗时基准；跑完强制重画当前页。 */
        if (s_displayBenchRequest != 0U)
        {
            s_displayBenchRequest = 0U;
            Display_Benchmark(&shared);
            previousVisualKey = 0xFFFFFFFFUL;
        }

        /* 曲线按固定周期采样，不随显示任务的唤醒频率漂移。 */
        if ((portTickType)(xTaskGetTickCount() - curveTick) >= MS_TO_TICKS(WASHER_UI_SAMPLE_MS))
        {
            curveTick = xTaskGetTickCount();
            WasherUi_Sample(&shared.ui);
        }

        if (selection != previousSelection)
            pageChanged = xTaskGetTickCount();
        previousSelection = selection;
        if (shared.ui.state == WSTATE_FAULT)
        {
            page = 0U;
        }
        else if (selection < WASHER_UI_PAGES)
        {
            page = selection;
        }
        else
        {
            if ((portTickType)(xTaskGetTickCount() - pageChanged) >= MS_TO_TICKS(DISPLAY_PAGE_PERIOD_MS))
            {
                pageChanged = xTaskGetTickCount();
                page = (uint8_t)((page + 1U) % WASHER_UI_PAGES);
            }
        }

        paintStarted = xTaskGetTickCount();
        visualKey = shared.ui.state == WSTATE_FAULT ? 0x100U + shared.ui.fault : page;
        /* 每帧开始时固定策略，串口切换不打断正在传输的帧。 */
        LCD_SetTransferYield(s_chunkedDisplay ? Display_TransferYield : 0);
        if (shared.ui.state == WSTATE_FAULT)
        {
            WasherUi_RenderFault(&shared.ui, (uint8_t)(visualKey != previousVisualKey));
        }
        else
        {
            WasherUi_RenderPage(&shared.ui, page, (uint8_t)(visualKey != previousVisualKey));
        }
        if (pageRequest != 0U)
        {
            s_pageLatencyMs = (portTickType)(xTaskGetTickCount() - requestedAt) * portTICK_RATE_MS;
            if (s_pageLatencyMs > s_pageMaxLatencyMs)s_pageMaxLatencyMs = s_pageLatencyMs;
        }
        previousVisualKey = visualKey;
        s_displayPaintMs = (portTickType)(xTaskGetTickCount() - paintStarted) * portTICK_RATE_MS;
        if (s_displayPaintMs > s_displayMaxPaintMs)
            s_displayMaxPaintMs = s_displayPaintMs;
        /* 二值信号合并重复请求；超时用于更新连续变化的参数。 */
        (void)xSemaphoreTake(s_displayWake, MS_TO_TICKS(DISPLAY_PERIOD_MS));
    }
}

/* 输出当前运行状态；温度单位为摄氏度，重量和污浊度按千分比表示。 */
#ifdef __CC_ARM
#pragma pop
#endif
static void Console_Status(void)
{
    SharedState_t shared;
    Shared_Get(&shared);
    UART1_Printf("STATUS %s %s fault=%s pause=%u\r\n",
        Washer_StateName(shared.ui.state), Washer_ProgramName(shared.ui.program),
        Washer_FaultName(shared.ui.fault), shared.ui.paused);
    UART1_Printf("W=%u/%u T=%u.%u RPM=%d load=%u soil=%u\r\n",
        shared.ui.waterMl, shared.ui.targetWaterMl,
        shared.ui.waterTempDeciC / 10U, shared.ui.waterTempDeciC % 10U,
        shared.ui.drumRpm, shared.ui.loadPermille, shared.ui.soilPermille);
    UART1_Printf("OUT inlet=%u drain=%u heat=%u lock=%u inject=%u\r\n",
        shared.ui.inletOn, shared.ui.drainOn, shared.ui.heaterOn,
        shared.ui.doorLocked, Plant_GetFaultMask());
    UART1_Printf("UP=%lus phase=%lus door_open=%u selftest=%u imbalance=%u\r\n",
        (unsigned long)(xTaskGetTickCount() / MS_TO_TICKS(1000)),
        (unsigned long)shared.ui.phaseSeconds, shared.ui.doorOpen,
        shared.ui.selfTest, shared.ui.imbalancePermille);
}

/* 输出任务、队列和内存诊断；循环次数和活动时间差不代表处理器占用率。 */
static void Console_Diagnostics(void)
{
    uint8_t index;
    uint32_t loops[6];
    portTickType lastTick[6];
    portTickType now;
    taskENTER_CRITICAL();
    now = xTaskGetTickCount();
    for (index = 0U; index < 6U; ++index)
    {
        loops[index] = s_taskLoops[index];
        lastTick[index] = s_taskLastTick[index];
    }
    taskEXIT_CRITICAL();
    UART1_Printf("RTOS free_heap=%u bytes rx_dropped=%lu\r\n",
        (unsigned)xPortGetFreeHeapSize(), (unsigned long)UART1_RxDropped());
    UART1_Printf("QUEUES sensor=%u actuator=%u event=%u command=%u\r\n",
        (unsigned)uxQueueMessagesWaiting(s_sensorQueue),
        (unsigned)uxQueueMessagesWaiting(s_actuatorQueue),
        (unsigned)uxQueueMessagesWaiting(s_eventQueue),
        (unsigned)uxQueueMessagesWaiting(s_commandQueue));
    UART1_Printf("receipt_dropped=%lu\r\n", (unsigned long)s_receiptDropped);
    UART1_Printf("DISPLAY paint_ms=%lu max_paint_ms=%lu\r\n",
        (unsigned long)s_displayPaintMs, (unsigned long)s_displayMaxPaintMs);
    UART1_Printf("DISPLAY chunk_bytes=%u yields=%lu\r\n",
        (unsigned)(s_chunkedDisplay ? LCD_TRANSFER_CHUNK_BYTES : 128U), (unsigned long)LCD_TransferYieldCount());
    UART1_Printf("PAGE edge_to_done_ms=%lu max_ms=%lu bus_ok=%u\r\n",
        (unsigned long)s_pageLatencyMs, (unsigned long)s_pageMaxLatencyMs, LCD_BusReady());
    UART1_Printf("PAGE_KEY down=%u irq_enabled=%u\r\n",
        (BSP_ReadButtonMask() & 8U) != 0U, (EXTI->IMR & 8U) != 0U);
    UART1_WriteString("TASK priority stack_min_bytes loops age_ms\r\n");
    for (index = 0U; index < 6U; ++index)
        UART1_Printf("%s %u %u %lu %lu\r\n", s_taskNames[index],
            (unsigned)uxTaskPriorityGet(s_taskHandles[index]),
            (unsigned)(uxTaskGetStackHighWaterMark(s_taskHandles[index]) *
                       sizeof(portSTACK_TYPE)), (unsigned long)loops[index],
            (unsigned long)((portTickType)(now - lastTick[index]) * portTICK_RATE_MS));
}

/* 根据当前状态输出演示提示，自检期间优先提示等待自动恢复。 */
static void Console_Guide(void)
{
    SharedState_t shared;
    Shared_Get(&shared);
    UART1_Printf("GUIDE %s %s inject=%u\r\n", Washer_StateName(shared.ui.state),
        Washer_ProgramName(shared.ui.program), Plant_GetFaultMask());
    if (shared.ui.selfTest != 0U)
        UART1_WriteString("SELFTEST: automatic door-fault demonstration and recovery; wait for IDLE.\r\n");
    else if (shared.ui.state == WSTATE_FAULT)
    {
        UART1_Printf("FAULT %s: read l; remove cause, close door, then s.\r\n",
            Washer_FaultName(shared.ui.fault));
        UART1_WriteString("c clears inlet/drain/imbalance injections; it does not reset the fault.\r\n");
    }
    else if (shared.ui.paused != 0U)
        UART1_WriteString("PAUSED: p shows outputs and RPM; s resumes. x forces emergency stop.\r\n");
    else if (shared.ui.state == WSTATE_IDLE)
        UART1_WriteString("IDLE: m selects program, s starts, t runs selftest (door closed).\r\n"
            "For a fault demo: choose QUICK; i/d/b toggles blockage or imbalance; s starts.\r\n");
    else if (shared.ui.state == WSTATE_FILLING || shared.ui.state == WSTATE_RINSE_FILL)
        UART1_WriteString("FILL: compare inlet output with water rise. i blocks flow; timeout is 30s.\r\n");
    else if (shared.ui.state == WSTATE_DRAIN)
        UART1_WriteString("DRAIN: compare drain output with water fall. d blocks flow; timeout is 30s.\r\n");
    else if (shared.ui.state == WSTATE_HEATING)
        UART1_WriteString("HEAT: watch temperature rise on LCD page 1. h injects an overtemp fault code.\r\n");
    else if (shared.ui.state == WSTATE_SPIN_UP || shared.ui.state == WSTATE_SPIN ||
             shared.ui.state == WSTATE_SPIN_REBALANCE)
        UART1_WriteString("SPIN: b forces imbalance and redistribution retries; p shows imbalance and RPM.\r\n");
    else
        UART1_WriteString("RUNNING: s pauses/resumes, x stops. p=status, v=stream, r=tasks.\r\n");
    UART1_WriteString("LCD 0=overview 1=sensors 2=outputs a=auto. Fault page always overrides.\r\n");
}

/* 读取输入任务的执行回执，由日志任务统一发送到串口。 */
static void Console_Receipts(void)
{
    CommandReceipt_t receipt;
    while (xQueueReceive(s_receiptQueue, &receipt, 0) == pdTRUE)
    {
        if (strchr("idbc", receipt.key) != 0)
            UART1_Printf("APPLIED %c inject=%u (I=%u D=%u B=%u)\r\n", receipt.key,
                receipt.faultMask, (receipt.faultMask & PLANT_FAULT_INLET) != 0U,
                (receipt.faultMask & PLANT_FAULT_DRAIN) != 0U,
                (receipt.faultMask & PLANT_FAULT_IMBALANCE) != 0U);
        else
            UART1_Printf("DISPATCHED %c; p checks resulting state, g shows conditions.\r\n",
                receipt.key);
    }
}

/* 回读当前 Flash 页中的有效事件记录。 */
static void Console_ReadLogs(void)
{
    uint8_t count = FlashLog_ReadAll(s_logReadback, LOG_MAX_RECORDS);
    uint8_t index;
    UART1_Printf("FLASH LOG records=%u\r\n", count);
    for (index = 0U; index < count; ++index)
        UART1_Printf("%lu %s %s %s\r\n",
            (unsigned long)s_logReadback[index].timestampSec,
            Washer_EventName((LogEvent_t)s_logReadback[index].event),
            Washer_StateName((WashingState_t)s_logReadback[index].state),
            Washer_FaultName((WashingFault_t)s_logReadback[index].fault));
}

/* 解析单字符命令；查询直接处理，控制命令通过队列交给输入任务。 */
static void Console_Poll(void)
{
    char key;
    uint8_t budget = 8U;
    while (budget-- != 0U && UART1_ReadChar(&key) != 0U)
    {
        if (key == '\r' || key == '\n' || key == ' ')
            continue;
        switch (key)
        {
        case '?':
            UART1_WriteString(
                "\r\nm=mode s=start/pause/reset x=E-STOP t=selftest\r\n"
                "p=status r=RTOS l=Flash logs v=stream on/off\r\n"
                "i=inlet block d=drain block b=imbalance (toggle)\r\n"
                "h=inject overtemp fault c=clear plant injections\r\n");
            UART1_WriteString("g=context guide 0/1/2=fixed LCD page a=auto pages\r\n"
                "f=toggle chunked/continuous display transfer\r\n"
                "q=page transfer benchmark (20 flips, standby only)\r\n"
                "QUEUED=accepted; APPLIED=injection set; DISPATCHED=control input sent.\r\n");
            break;
        case 'g': Console_Guide(); break;
        case 'q':
            s_displayBenchRequest = 1U;
            (void)xSemaphoreGive(s_displayWake);
            UART1_WriteString("PAGE_BENCH queued: time the flip burst with a stopwatch\r\n");
            break;
        case 'f':
            s_chunkedDisplay = s_chunkedDisplay == 0U ? 1U : 0U;
            (void)xSemaphoreGive(s_displayWake);
            UART1_Printf("DISPLAY transfer=%s (next frame)\r\n", s_chunkedDisplay ? "chunked" : "continuous");
            break;
        case '0': case '1': case '2': case '3':
            s_lcdSelection = (uint8_t)(key - '0');
            (void)xSemaphoreGive(s_displayWake);
            UART1_Printf("LCD fixed page %u (fault overrides)\r\n", s_lcdSelection);
            break;
        case 'a':
            s_lcdSelection = WASHER_UI_PAGES;
            (void)xSemaphoreGive(s_displayWake);
            UART1_WriteString("LCD auto pages\r\n");
            break;
        case 'p': Console_Status(); break;
        case 'r': Console_Diagnostics(); break;
        case 'l': Console_ReadLogs(); break;
        case 'v':
            s_stream = (uint8_t)!s_stream;
            UART1_Printf("STREAM %u\r\n", s_stream);
            break;
        default:
            if (strchr("msxtidbhc", key) == 0)
                UART1_Printf("ERROR unknown key %c; ?=help\r\n", key);
            else if (xQueueSend(s_commandQueue, &key, 0) != pdTRUE)
                UART1_WriteString("BUSY command queue full\r\n");
            else
                UART1_Printf("QUEUED %c\r\n", key);
            break;
        }
    }
}

/* 日志任务：统一处理串口输出、命令解析、周期遥测和 Flash 事件写入。 */
static void LoggerTask(void *argument)
{
    EventMessage_t message;
    LogRecord_t record;
    portTickType lastStream = xTaskGetTickCount();

    (void)argument;
    for (;;)
    {
        TaskHeartbeat(5U);
        Console_Receipts();
        Console_Poll();
        if (s_stream != 0U &&
            (portTickType)(xTaskGetTickCount() - lastStream) >= MS_TO_TICKS(1000))
        {
            lastStream = xTaskGetTickCount();
            Console_Status();
        }
        if (xQueueReceive(s_eventQueue, &message, MS_TO_TICKS(20)) == pdTRUE)
        {
            BuildLogRecord(&message, &record);
            if (FlashLog_Append(&record) == 0U)
            {
                UART1_WriteString("Flash log write failed\r\n");
            }
            Shared_SetLastLog(&record);
            UART1_Printf("[%lu s] %-8s state=%s fault=%s W=%u T=%u RPM=%d\r\n",
                         (unsigned long)record.timestampSec,
                         Washer_EventName((LogEvent_t)record.event),
                         Washer_StateName((WashingState_t)record.state),
                         Washer_FaultName((WashingFault_t)record.fault),
                         record.waterMl,
                         record.waterTempDeciC,
                         record.drumRpm);
        }
    }
}

/* 空闲时等待中断，避免 Proteus 不断模拟无意义的空转指令。
 * SysTick 每毫秒唤醒处理器，翻页外部中断也可立即唤醒。 */
void vApplicationIdleHook(void)
{
    __WFI();
}

/* 动态内存申请失败时关闭中断并保持报警，停止正常任务运行。 */
void vApplicationMallocFailedHook(void)
{
    taskDISABLE_INTERRUPTS();
    BSP_SetBuzzer(1U);
    for (;;)
    {
    }
}

/* 检测到任务栈溢出时关闭中断并保持报警。 */
void vApplicationStackOverflowHook(xTaskHandle task, signed char *name)
{
    (void)task;
    (void)name;
    taskDISABLE_INTERRUPTS();
    BSP_SetBuzzer(1U);
    for (;;)
    {
    }
}

/* 初始化硬件、对象模型、状态机和队列，创建六个任务并启动调度器。 */
void App_Run(void)
{
    LogRecord_t boot;
    ActuatorCommand_t initialCommand;
    uint8_t initialEvent;
    SensorInput_t initialSensor;
    PlantState_t initialPlant;
    UiSnapshot_t initialUi;
    EventMessage_t bootMessage;
    portBASE_TYPE result;

    memset(&s_shared, 0, sizeof(s_shared));
    memset(&initialCommand, 0, sizeof(initialCommand));
    BSP_Init();
    BSP_ClearEmergencyLockout();
    NVIC_PriorityGroupConfig(NVIC_PriorityGroup_4);
    Plant_Init();
    Control_Init();
    FlashLog_Init();

    s_shared.sensor.loadPermille = BSP_ReadLoadPermille();
    s_shared.sensor.soilPermille = BSP_ReadSoilPermille();
    s_shared.sensor.doorOpen = BSP_ReadDoorOpen();
    CopySnapshot(&s_shared.plant, Plant_GetState(), sizeof(s_shared.plant));
    s_shared.lastLog = FlashLog_Last();
    CopySnapshot(&initialSensor, &s_shared.sensor, sizeof(initialSensor));
    CopySnapshot(&initialPlant, &s_shared.plant, sizeof(initialPlant));
    Control_Update(&initialSensor, &initialPlant, 0U, &initialCommand,
                   &initialUi, &initialEvent);
    CopySnapshot(&s_shared.ui, &initialUi, sizeof(s_shared.ui));

    bootMessage.timestampSec = 0U;
    bootMessage.waterMl = 0U;
    bootMessage.waterTempDeciC = 250U;
    bootMessage.drumRpm = 0;
    bootMessage.state = WSTATE_IDLE;
    bootMessage.fault = FAULT_NONE;
    bootMessage.program = PROGRAM_AUTO;
    bootMessage.event = LOG_EVENT_BOOT;
    BuildLogRecord(&bootMessage, &boot);
    (void)FlashLog_Append(&boot);
    CopySnapshot(&s_shared.lastLog, &boot, sizeof(s_shared.lastLog));

    s_sharedMutex = xSemaphoreCreateMutex();
    vSemaphoreCreateBinary(s_displayWake);
    if (s_displayWake != 0)
        (void)xSemaphoreTake(s_displayWake, 0);
    s_sensorQueue = xQueueCreate(SENSOR_QUEUE_LENGTH, sizeof(SensorInput_t));
    s_actuatorQueue = xQueueCreate(ACTUATOR_QUEUE_LENGTH,
                                   sizeof(ActuatorCommand_t));
    s_commandQueue = xQueueCreate(COMMAND_QUEUE_LENGTH, sizeof(char));
    s_receiptQueue = xQueueCreate(COMMAND_QUEUE_LENGTH, sizeof(CommandReceipt_t));
    s_eventQueue = xQueueCreate(EVENT_QUEUE_LENGTH, sizeof(EventMessage_t));

    if (s_displayWake == 0 || s_sharedMutex == 0 || s_sensorQueue == 0 || s_actuatorQueue == 0 ||
        s_eventQueue == 0 || s_commandQueue == 0 || s_receiptQueue == 0)
    {
        BSP_SetBuzzer(1U);
        for (;;)
        {
        }
    }

    UART1_WriteString("\r\nClassroom washer v2 ready. Type ? for help, g for guide.\r\n");
    UART1_Printf("Last log: event=%s state=%s fault=%s\r\n",
                 Washer_EventName((LogEvent_t)s_shared.lastLog.event),
                 Washer_StateName((WashingState_t)s_shared.lastLog.state),
                 Washer_FaultName((WashingFault_t)s_shared.lastLog.fault));

    result = xTaskCreate((pdTASK_CODE)SafetyTask, (const signed char *)"safety",
                         TASK_STACK_SAFETY, 0, PRIORITY_SAFETY, &s_taskHandles[0]);
    if (result == pdPASS)
        result = xTaskCreate((pdTASK_CODE)ControlTask,
                             (const signed char *)"control",
                             TASK_STACK_CONTROL, 0, PRIORITY_CONTROL, &s_taskHandles[1]);
    if (result == pdPASS)
        result = xTaskCreate((pdTASK_CODE)PlantTask,
                             (const signed char *)"plant",
                             TASK_STACK_PLANT, 0, PRIORITY_PLANT, &s_taskHandles[2]);
    if (result == pdPASS)
        result = xTaskCreate((pdTASK_CODE)InputTask,
                             (const signed char *)"input",
                             TASK_STACK_INPUT, 0, PRIORITY_INPUT, &s_taskHandles[3]);
    if (result == pdPASS)
        result = xTaskCreate((pdTASK_CODE)DisplayTask,
                             (const signed char *)"display",
                             TASK_STACK_DISPLAY, 0, PRIORITY_DISPLAY, &s_taskHandles[4]);
    if (result == pdPASS)
        result = xTaskCreate((pdTASK_CODE)LoggerTask,
                             (const signed char *)"logger",
                             TASK_STACK_LOGGER, 0, PRIORITY_LOGGER, &s_taskHandles[5]);

    if (result != pdPASS)
    {
        BSP_SetBuzzer(1U);
        for (;;)
        {
        }
    }

    vTaskStartScheduler();
    for (;;)
    {
    }
}

