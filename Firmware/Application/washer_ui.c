/* 128×64 中文 OLED 的界面层：把状态快照排成四页图形化画面。
 * 只依赖 lcd1602 的画布原语与 measurement_scale 的换算，不引用 FreeRTOS，
 * 因此同一份代码可以在主机上编译，用来出预览和做排版检查。
 *
 * 排版约定：屏幕高 64 像素，顶部 0~15 为状态行（含分隔线），
 * 下面三条 16 像素高的仪表带分别位于 y=16、32、48。
 * 文本一律用 UTF-8 转义书写，避免主机编码影响编译结果；
 * 汉字必须已收录在 oled_font.h，缺字会静默不显示。 */
#include "washer_ui.h"
#include "lcd1602.h"
#include "measurement_scale.h"
#include <stdio.h>

#define UI_BAND_TOP(band) ((uint8_t)((band) * 16U))
#define UI_BAR_X          34U
#define UI_BAR_W          60U
#define UI_VALUE_X        96U
#define UI_PAGE_DOT_X     106U

/* 曲线环形缓冲：温度按摄氏度、转速按满量程归一，都压到 0~100。 */
static uint8_t s_curveTemp[WASHER_UI_CURVE_SAMPLES];
static uint8_t s_curveRpm[WASHER_UI_CURVE_SAMPLES];
static uint8_t s_curveHead;
static uint8_t s_curveFilled;

static const char *StateChinese(WashingState_t state)
{
    static const char *const names[]={"\xE5\xBE\x85\xE6\x9C\xBA","\xE9\x94\x81\xE9\x97\xA8","\xE8\xBF\x9B\xE6\xB0\xB4","\xE5\x8A\xA0\xE7\x83\xAD","\xE6\xAD\xA3\xE8\xBD\xAC\xE6\xB4\x97\xE6\xB6\xA4","\xE6\xB4\x97\xE6\xB6\xA4\xE5\x81\x9C\xE9\xA1\xBF","\xE5\x8F\x8D\xE8\xBD\xAC\xE6\xB4\x97\xE6\xB6\xA4","\xE6\x8E\x92\xE6\xB0\xB4","\xE6\xBC\x82\xE6\xB4\x97\xE8\xBF\x9B\xE6\xB0\xB4","\xE6\xAD\xA3\xE8\xBD\xAC\xE6\xBC\x82\xE6\xB4\x97","\xE6\xBC\x82\xE6\xB4\x97\xE5\x81\x9C\xE9\xA1\xBF","\xE5\x8F\x8D\xE8\xBD\xAC\xE6\xBC\x82\xE6\xB4\x97","\xE8\x84\xB1\xE6\xB0\xB4\xE5\x8A\xA0\xE9\x80\x9F","\xE9\xAB\x98\xE9\x80\x9F\xE8\x84\xB1\xE6\xB0\xB4","\xE9\x87\x8D\xE6\x96\xB0\xE5\x88\x86\xE5\xB8\x83","\xE5\x81\x9C\xE6\x9C\xBA\xE7\xAD\x89\xE5\xBE\x85","\xE8\xA7\xA3\xE9\x94\x81","\xE6\x95\x85\xE9\x9A\x9C"};
    return (unsigned)state < 18U ? names[state] : "\xE6\x9C\xAA\xE7\x9F\xA5\xE7\x8A\xB6\xE6\x80\x81";
}

static const char *ProgramChinese(WashingProgram_t program)
{
    static const char *const names[]={"\xE8\x87\xAA\xE5\x8A\xA8","\xE5\xBF\xAB\xE6\xB4\x97","\xE6\xA0\x87\xE5\x87\x86","\xE5\xBC\xBA\xE6\xB4\x97","\xE7\xBE\x8A\xE6\xAF\x9B"};
    return (unsigned)program < 5U ? names[program] : "\xE6\x9C\xAA\xE7\x9F\xA5";
}

static const char *FaultChinese(WashingFault_t fault)
{
    static const char *const names[]={"\xE6\x97\xA0\xE6\x95\x85\xE9\x9A\x9C","\xE9\x97\xA8\xE6\x9C\xAA\xE5\x85\xB3\xE9\x97\xAD","\xE8\xBF\x9B\xE6\xB0\xB4\xE8\xB6\x85\xE6\x97\xB6","\xE6\x8E\x92\xE6\xB0\xB4\xE8\xB6\x85\xE6\x97\xB6","\xE6\xB8\xA9\xE5\xBA\xA6\xE8\xBF\x87\xE9\xAB\x98","\xE8\xB4\x9F\xE8\xBD\xBD\xE4\xB8\x8D\xE5\xB9\xB3\xE8\xA1\xA1","\xE7\xB4\xA7\xE6\x80\xA5\xE5\x81\x9C\xE6\xAD\xA2","\xE5\x81\x9C\xE8\xBD\xAC\xE8\xB6\x85\xE6\x97\xB6"};
    return (unsigned)fault < 8U ? names[fault] : "\xE6\x9C\xAA\xE7\x9F\xA5\xE6\x95\x85\xE9\x9A\x9C";
}

static void DrawCentered(uint8_t y, const char *text)
{
    unsigned int width = LCD_TextWidth(text);
    LCD_DrawText(width < 128U ? (uint8_t)((128U - width) / 2U) : 0U, y, text);
}

/* 带边框的横向条形仪表，percent 取 0~100。 */
static void DrawBar(uint8_t x, uint8_t y, uint8_t w, uint8_t h, unsigned int percent)
{
    unsigned int inner = (unsigned int)w - 3U;
    unsigned int fill;
    if (percent > 100U) percent = 100U;
    fill = inner * percent / 100U;
    LCD_FillRect(x, y, w, h, 0U);
    LCD_FillRect(x, y, w, 1U, 1U);
    LCD_FillRect(x, (uint8_t)(y + h - 1U), w, 1U, 1U);
    LCD_FillRect(x, y, 1U, h, 1U);
    LCD_FillRect((uint8_t)(x + w - 1U), y, 1U, h, 1U);
    if (fill != 0U)
        LCD_FillRect((uint8_t)(x + 1U), (uint8_t)(y + 1U), (uint8_t)fill, (uint8_t)(h - 2U), 1U);
}

/* 一条仪表带：左标签、中间条形、右数值。标签宽度按两字（32 像素）预留。 */
static void DrawGauge(uint8_t band, const char *label, unsigned int percent, const char *value)
{
    uint8_t top = UI_BAND_TOP(band);
    LCD_DrawText(0U, top, label);
    DrawBar((uint8_t)UI_BAR_X, (uint8_t)(top + 2U), (uint8_t)UI_BAR_W, 12U, percent);
    LCD_DrawText((uint8_t)UI_VALUE_X, top, value);
}

/* 开关指示：实心方块为开，空心为关。 */
static void DrawToggle(uint8_t x, uint8_t y, uint8_t on)
{
    LCD_FillRect(x, y, 13U, 13U, 0U);
    LCD_FillRect(x, y, 13U, 2U, 1U);
    LCD_FillRect(x, (uint8_t)(y + 11U), 13U, 2U, 1U);
    LCD_FillRect(x, y, 2U, 13U, 1U);
    LCD_FillRect((uint8_t)(x + 11U), y, 2U, 13U, 1U);
    if (on != 0U) LCD_FillRect((uint8_t)(x + 3U), (uint8_t)(y + 3U), 7U, 7U, 1U);
}

/* 页码：四个方块，当前页更高，避免再占一行文本。 */
static void DrawPageDots(uint8_t page)
{
    uint8_t index;
    for (index = 0U; index < WASHER_UI_PAGES; ++index)
    {
        uint8_t x = (uint8_t)(UI_PAGE_DOT_X + index * 6U);
        if (index == page) LCD_FillRect(x, 2U, 4U, 12U, 1U);
        else LCD_FillRect(x, 5U, 4U, 6U, 1U);
    }
}

/* 顶部状态行：运行阶段、洗涤程序、页码块，底部一条分隔线。
 * 这组内容在四页之间一致，翻页时只差页码块，可以少传一些像素。 */
static void DrawHeader(const UiSnapshot_t *ui, uint8_t page)
{
    const char *stage = ui->selfTest ? "\xE8\x87\xAA\xE6\xA3\x80\xE8\xBF\x90\xE8\xA1\x8C" :
        (ui->paused ? "\xE5\xB7\xB2\xE6\x9A\x82\xE5\x81\x9C" :
        (ui->cycleComplete ? "\xE6\xB4\x97\xE6\xB6\xA4\xE5\xAE\x8C\xE6\x88\x90" :
         StateChinese(ui->state)));
    unsigned int stageWidth = LCD_TextWidth(stage);
    LCD_DrawText(0U, 0U, stage);
    if (stageWidth + 4U < UI_PAGE_DOT_X)
        LCD_DrawText((uint8_t)(stageWidth + 4U), 0U, ProgramChinese(ui->program));
    LCD_FillRect(0U, 15U, 128U, 1U, 1U);
    DrawPageDots(page);
}

/* 曲线页：下面是 46 像素高的绘图区，温度实线、转速虚线，各自按满量程归一。 */
static void DrawCurve(void)
{
    unsigned int index, count, oldest;
    LCD_FillRect(0U, 17U, 1U, 47U, 1U);
    LCD_FillRect(127U, 17U, 1U, 47U, 1U);
    LCD_FillRect(0U, 63U, 128U, 1U, 1U);
    for (index = 1U; index < 4U; ++index)
    {
        unsigned int y = 17U + index * 12U;
        unsigned int x;
        for (x = 2U; x < 126U; x += 4U) LCD_FillRect((uint8_t)x, (uint8_t)y, 2U, 1U, 1U);
    }
    count = s_curveFilled;
    if (count == 0U) return;
    if (count > WASHER_UI_CURVE_SAMPLES) count = WASHER_UI_CURVE_SAMPLES;
    oldest = (unsigned int)(s_curveHead + WASHER_UI_CURVE_SAMPLES - count) % WASHER_UI_CURVE_SAMPLES;
    for (index = 0U; index < count; ++index)
    {
        unsigned int slot = (oldest + index) % WASHER_UI_CURVE_SAMPLES;
        unsigned int x = 2U + index;
        unsigned int yTemp = 62U - (unsigned int)s_curveTemp[slot] * 44U / 100U;
        unsigned int yRpm = 62U - (unsigned int)s_curveRpm[slot] * 44U / 100U;
        if (x >= 127U) break;
        LCD_FillRect((uint8_t)x, (uint8_t)yTemp, 1U, 2U, 1U);
        if ((index & 1U) != 0U) LCD_FillRect((uint8_t)x, (uint8_t)yRpm, 1U, 1U, 1U);
    }
}

void WasherUi_Reset(void)
{
    unsigned int index;
    for (index = 0U; index < WASHER_UI_CURVE_SAMPLES; ++index)
    {
        s_curveTemp[index] = 0U;
        s_curveRpm[index] = 0U;
    }
    s_curveHead = 0U;
    s_curveFilled = 0U;
}

void WasherUi_Sample(const UiSnapshot_t *ui)
{
    unsigned int temp = (unsigned int)ui->waterTempDeciC / 10U;
    int rpm = ui->drumRpm < 0 ? -ui->drumRpm : ui->drumRpm;
    unsigned int normalized = (unsigned int)rpm * 100U / WASHER_UI_CURVE_MAX_RPM;
    if (temp > WASHER_UI_CURVE_MAX_C) temp = WASHER_UI_CURVE_MAX_C;
    if (normalized > 100U) normalized = 100U;
    s_curveTemp[s_curveHead] = (uint8_t)temp;
    s_curveRpm[s_curveHead] = (uint8_t)normalized;
    s_curveHead = (uint8_t)((s_curveHead + 1U) % WASHER_UI_CURVE_SAMPLES);
    if (s_curveFilled < WASHER_UI_CURVE_SAMPLES) ++s_curveFilled;
}

void WasherUi_RenderPage(const UiSnapshot_t *ui, uint8_t page, uint8_t pageChange)
{
    char text[24];
    unsigned int percent;
    LCD_CanvasBegin(pageChange);
    DrawHeader(ui, page);
    if (page == 1U)
    {
        (void)snprintf(text,sizeof(text),"%u%%",Measurement_Percent(ui->loadPermille));
        DrawGauge(1U, "\xE9\x87\x8D\xE9\x87\x8F", Measurement_Percent(ui->loadPermille), text);
        (void)snprintf(text,sizeof(text),"%u%%",Measurement_Percent(ui->soilPermille));
        DrawGauge(2U, "\xE6\xB1\xA1", Measurement_Percent(ui->soilPermille), text);
        percent = ui->imbalancePermille > 999U ? 999U : ui->imbalancePermille;
        (void)snprintf(text,sizeof(text),"%u",percent);
        DrawGauge(3U, "\xE4\xB8\x8D\xE5\xB9\xB3", percent / 10U, text);
    }
    else if (page == 2U)
    {
        LCD_DrawText(0U, UI_BAND_TOP(1), "\xE8\xBF\x9B\xE6\xB0\xB4");
        DrawToggle(34U, 18U, ui->inletOn);
        LCD_DrawText(56U, UI_BAND_TOP(1), "\xE6\x8E\x92\xE6\xB0\xB4");
        DrawToggle(90U, 18U, ui->drainOn);
        LCD_DrawText(0U, UI_BAND_TOP(2), "\xE5\x8A\xA0\xE7\x83\xAD");
        DrawToggle(34U, 34U, ui->heaterOn);
        LCD_DrawText(56U, UI_BAND_TOP(2), "\xE9\x97\xA8\xE9\x94\x81");
        DrawToggle(90U, 34U, ui->doorLocked);
        percent = (unsigned int)(ui->drumRpm < 0 ? -ui->drumRpm : ui->drumRpm);
        if (percent > WASHER_UI_CURVE_MAX_RPM) percent = WASHER_UI_CURVE_MAX_RPM;
        (void)snprintf(text,sizeof(text),"%d",ui->drumRpm);
        DrawGauge(3U, "\xE8\xBD\xAC\xE9\x80\x9F", percent * 100U / WASHER_UI_CURVE_MAX_RPM, text);
    }
    else if (page == 3U)
    {
        DrawCurve();
    }
    else
    {
        (void)snprintf(text,sizeof(text),"%u%%",ui->progressPercent);
        DrawGauge(1U, "\xE8\xBF\x9B\xE5\xBA\xA6", ui->progressPercent, text);
        percent = ui->targetWaterMl == 0U ? 0U :
                  (unsigned int)ui->waterMl * 100U / ui->targetWaterMl;
        (void)snprintf(text,sizeof(text),"%u",ui->waterMl);
        DrawGauge(2U, "\xE6\xB0\xB4\xE9\x87\x8F", percent, text);
        (void)snprintf(text,sizeof(text),"%u.%u",ui->waterTempDeciC / 10U, ui->waterTempDeciC % 10U);
        DrawGauge(3U, "\xE6\xB0\xB4\xE6\xB8\xA9",
                  (unsigned int)ui->waterTempDeciC / 10U, text);
    }
    LCD_CanvasEnd();
}

void WasherUi_RenderFault(const UiSnapshot_t *ui, uint8_t pageChange)
{
    LCD_CanvasBegin(pageChange);
    LCD_FillRect(0U, 0U, 128U, 16U, 1U);
    LCD_DrawTextInvert(0U, 0U, "\xE6\x95\x85\xE9\x9A\x9C\xE6\x8A\xA5\xE8\xAD\xA6");
    DrawCentered(20U, FaultChinese(ui->fault));
    DrawCentered(36U, ui->selfTest ? "\xE8\x87\xAA\xE6\xA3\x80\xE8\x87\xAA\xE5\x8A\xA8\xE6\x81\xA2\xE5\xA4\x8D" :
                                    "\xE6\x8E\x92\xE9\x99\xA4\xE6\x95\x85\xE9\x9A\x9C\xE5\x85\xB3\xE9\x97\xA8");
    DrawCentered(48U, ui->selfTest ? "\xE8\xAF\xB7\xE7\xA8\x8D\xE5\x80\x99" :
                                    "\xE6\x8C\x89\xE5\x90\xAF\xE5\x8A\xA8\xE9\x94\xAE\xE5\xA4\x8D\xE4\xBD\x8D");
    LCD_CanvasEnd();
}
