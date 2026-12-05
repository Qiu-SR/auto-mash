/* 图形化界面排版与负载检查。真实渲染代码来自 washer_ui.c，
 * LCD 的 WriteRange 换成计数桩，因此统计到的点阵字节就是总线实际发送量。
 *
 * 检查内容：
 *   1. 四页与故障页都能画出来，并给出整页重绘与同页数值更新的字节数；
 *   2. 顶部状态行的“阶段 + 程序”在各种最长取值下都不会压到页码块；
 *   3. 故障页的居中文本不会越界。
 * 汉字必须已收录在 oled_font.h；缺字会静默不显示，本检查无法发现，
 * 新增文案请先用 Validation/Check-OledGlyphs.py 核对字库。 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "lcd1602.h"
#include "washer_types.h"

static unsigned char screen[1024];
static volatile unsigned char rowBuffer[256];
static unsigned char cursorRow;
static char textBuffer[64];
static char lastLines[4][64];
static volatile unsigned char backBuffer[1024];
static unsigned char dirtyStart[8], dirtyEnd[8];
static unsigned char frameActive, hideDuringFlush;
static void (*transferYield)(void);
static volatile uint32_t transferYieldCount;
static unsigned count, rangeCount;
static unsigned char displayOn = 1;
static unsigned char ram[1024];

static void Command(unsigned char value)
{
    assert(value == 0xAE || value == 0xAF);
    displayOn = (value == 0xAF);
}

static void WriteRange(unsigned char page, unsigned char first,
                       unsigned char last, const unsigned char *data)
{
    unsigned x;
    ++rangeCount;
    if (frameActive && hideDuringFlush) assert(displayOn == 0);
    for (x = first; x <= last; x++) { ram[page * 128 + x] = data[x]; ++count; }
}

#include "oled_font.h"
/* CURRENT_LCD_PRINT_LINE */
#include "washer_ui.c"

static UiSnapshot_t BaseSnapshot(void)
{
    UiSnapshot_t ui;
    memset(&ui, 0, sizeof(ui));
    ui.state = WSTATE_WASH_FORWARD;
    ui.program = PROGRAM_AUTO;
    ui.progressPercent = 45U;
    ui.loadPermille = 400U;
    ui.soilPermille = 400U;
    ui.waterMl = 1200U;
    ui.targetWaterMl = 3600U;
    ui.waterTempDeciC = 250U;
    ui.drumRpm = 450;
    ui.imbalancePermille = 280U;
    ui.inletOn = 1U;
    ui.doorLocked = 1U;
    return ui;
}

int main(void)
{
    UiSnapshot_t ui = BaseSnapshot();
    unsigned page, index, i;

    /* 曲线先造一段历史，否则第 4 页只有空坐标框。 */
    WasherUi_Reset();
    for (i = 0; i < WASHER_UI_CURVE_SAMPLES; ++i)
    {
        UiSnapshot_t sample = ui;
        sample.waterTempDeciC = (uint16_t)(250U + i * 300U / WASHER_UI_CURVE_SAMPLES);
        sample.drumRpm = (int16_t)(i < 60U ? 450 : (i < 70U ? 0 : 300 + (i - 70) * 15));
        WasherUi_Sample(&sample);
    }

    puts("--- 整页绘制（相当于翻页） ---");
    for (page = 0; page < WASHER_UI_PAGES; ++page)
    {
        memset(ram, 0, sizeof(ram));
        memset(screen, 0, sizeof(screen));
        count = 0U; rangeCount = 0U;
        WasherUi_RenderPage(&ui, (uint8_t)page, 1U);
        assert(count > 0U);
        assert(count <= 1024U);
        printf("page %u: %u pixel bytes, %u ranges\n", page + 1U, count, rangeCount);
    }

    memset(ram, 0, sizeof(ram));
    memset(screen, 0, sizeof(screen));
    count = 0U; rangeCount = 0U;
    ui.fault = FAULT_OVER_TEMPERATURE;
    WasherUi_RenderFault(&ui, 1U);
    printf("fault page: %u pixel bytes, %u ranges\n", count, rangeCount);
    ui.fault = FAULT_NONE;

    puts("--- 同页数值更新（不清屏） ---");
    memset(ram, 0, sizeof(ram));
    memset(screen, 0, sizeof(screen));
    WasherUi_RenderPage(&ui, 0U, 1U);
    for (i = 0; i < 4U; ++i)
    {
        ui.progressPercent += 1U;
        ui.waterMl += 40U;
        count = 0U; rangeCount = 0U;
        WasherUi_RenderPage(&ui, 0U, 0U);
        printf("progress %u%%: %u pixel bytes, %u ranges\n", ui.progressPercent, count, rangeCount);
        assert(count < 128U);
    }

    /* 顶部状态行必须给页码块让出位置：阶段 + 间隔 + 程序 不超过 106 像素。 */
    puts("--- 状态行宽度 ---");
    for (index = 0; index < 18U; ++index)
    {
        unsigned stageWidth = LCD_TextWidth(StateChinese((WashingState_t)index));
        unsigned widest = 0U;
        for (page = 0; page < 5U; ++page)
        {
            unsigned w = LCD_TextWidth(ProgramChinese((WashingProgram_t)page));
            if (w > widest) widest = w;
        }
        if (stageWidth + 4U + widest > 106U)
        {
            printf("stage %u too wide: %u\n", index, stageWidth);
            assert(0);
        }
    }
    /* 暂停、自检、完成三种替代文案同样要满足。 */
    assert(LCD_TextWidth("\xE8\x87\xAA\xE6\xA3\x80\xE8\xBF\x90\xE8\xA1\x8C") + 4U + 32U <= 106U);
    assert(LCD_TextWidth("\xE5\xB7\xB2\xE6\x9A\x82\xE5\x81\x9C") + 4U + 32U <= 106U);
    assert(LCD_TextWidth("\xE6\xB4\x97\xE6\xB6\xA4\xE5\xAE\x8C\xE6\x88\x90") + 4U + 32U <= 106U);
    puts("stage and program fit before page dots PASS");

    /* 故障页居中文本不能越界。 */
    puts("--- 故障页宽度 ---");
    for (index = 0; index < 8U; ++index)
    {
        unsigned w = LCD_TextWidth(FaultChinese((WashingFault_t)index));
        if (w > 128U) { printf("fault %u too wide\n", index); assert(0); }
    }
    assert(LCD_TextWidth("\xE6\x8E\x92\xE9\x99\xA4\xE6\x95\x85\xE9\x9A\x9C\xE5\x85\xB3\xE9\x97\xA8") <= 128U);
    assert(LCD_TextWidth("\xE8\x87\xAA\xE6\xA3\x80\xE8\x87\xAA\xE5\x8A\xA8\xE6\x81\xA2\xE5\xA4\x8D") <= 128U);
    puts("fault page text fits 128 pixels PASS");

    puts("all layout checks PASS");
    return 0;
}
