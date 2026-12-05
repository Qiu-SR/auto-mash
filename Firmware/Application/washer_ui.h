#ifndef WASHER_UI_H
#define WASHER_UI_H

#include "stdint.h"
#include "washer_types.h"

/* 显示页：0 总览、1 参数、2 执行器、3 曲线。故障页独立，优先于全部页面。 */
#define WASHER_UI_PAGES 4U

/* 曲线窗口的采样点数，横向一格一点，与绘图区宽度对应。 */
#define WASHER_UI_CURVE_SAMPLES 124U

/* 曲线采样周期，单位毫秒。124 点 × 500 ms 约等于 62 秒窗口。 */
#define WASHER_UI_SAMPLE_MS 500U

/* 平台模型给出的满量程，用于把曲线归一化到 0~100。 */
#define WASHER_UI_CURVE_MAX_RPM 1200U
#define WASHER_UI_CURVE_MAX_C 100U

/* 清空曲线历史。上电或重新开始洗涤时调用。 */
void WasherUi_Reset(void);

/* 记一个曲线采样点，由显示任务按固定周期调用。 */
void WasherUi_Sample(const UiSnapshot_t *ui);

/* 画一页并提交。pageChange 为真时整页换页（传输期间熄屏）。
 * 调用前由显示任务设置 LCD_SetTransferYield。 */
void WasherUi_RenderPage(const UiSnapshot_t *ui, uint8_t page, uint8_t pageChange);

/* 画故障页，优先于任何普通页面。 */
void WasherUi_RenderFault(const UiSnapshot_t *ui, uint8_t pageChange);

#endif
