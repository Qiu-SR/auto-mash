#ifndef LCD1602_H
#define LCD1602_H

#include "stdint.h"

#define LCD_TRANSFER_CHUNK_BYTES 32U
/* 仅显示任务注册；初始化阶段不调用 RTOS 延时。回调不可重入显示驱动。 */
void LCD_SetTransferYield(void (*yieldFunction)(void));
uint32_t LCD_TransferYieldCount(void);

uint8_t LCD_BusReady(void);
void LCD_Init(void);
void LCD_Clear(void);
void LCD_BeginFrame(uint8_t pageChange);
void LCD_EndFrame(void);
void LCD_SetCursor(uint8_t row, uint8_t column);
void LCD_WriteChar(char value);
void LCD_WriteString(const char *text);
void LCD_PrintLine(uint8_t row, const char *text);
void LCD_Printf(uint8_t row, const char *format, ...);

/* 图形化界面使用的画布原语：只改后台缓冲，由 LCD_CanvasEnd 统一增量发送。 */
void LCD_CanvasBegin(uint8_t pageChange);
void LCD_CanvasEnd(void);
void LCD_FillRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t on);
void LCD_InvertRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h);
void LCD_DrawBitmap(uint8_t x, uint8_t y, uint8_t w, uint8_t h, const unsigned char *bits);
void LCD_DrawText(uint8_t x, uint8_t y, const char *text);
void LCD_DrawTextInvert(uint8_t x, uint8_t y, const char *text);
unsigned int LCD_TextWidth(const char *text);

#endif

