/* 128×64 中文 OLED 驱动。沿用原液晶接口名，减少应用层改动。
 * PB0 为时钟、PB1 为数据，均为开漏输出；外接 4.7k 上拉。
 * 字符串使用 UTF-8，中文采用固化的 16×16 点阵，无需外部字库。 */
#include "lcd1602.h"
#include "stm32f10x.h"
#include "bsp.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "oled_font.h"

/* 仅对点阵驱动启用局部优化，减少逐位总线发送的指令开销。 */
#ifdef __CC_ARM
#pragma O2
#endif
static unsigned char screen[1024];
static volatile unsigned char rowBuffer[256];
static unsigned char busReady;
static unsigned char cursorRow;
static char textBuffer[64];
/* 缓存上一帧文本，内容未变时跳过字模查找与点阵生成。 */
static char lastLines[4][64];
/* 前台缓冲代表已显示内容；后台缓冲用于完整页面合成。 */
static volatile unsigned char backBuffer[1024];
static unsigned char dirtyStart[8], dirtyEnd[8];
static unsigned char frameActive, hideDuringFlush;
static void (*transferYield)(void);
static volatile uint32_t transferYieldCount;
#define SCL(v) do { if(v) GPIOB->BSRR=GPIO_Pin_0; else GPIOB->BRR=GPIO_Pin_0; } while(0)
#define SDA(v) do { if(v) GPIOB->BSRR=GPIO_Pin_1; else GPIOB->BRR=GPIO_Pin_1; } while(0)
/* 使用内联延时，避免每一位数据反复调用延时函数。
 * 显式保留时钟高低电平的最小延时，不能直接删空。 */
#define PauseBus() do { __NOP(); __NOP(); __NOP(); __NOP(); __NOP(); __NOP(); __NOP(); __NOP(); } while(0)
static void StartBus(void) { SDA(1);SCL(1);PauseBus();SDA(0);PauseBus();SCL(0); }
static void StopBus(void) { SDA(0);SCL(1);PauseBus();SDA(1);PauseBus(); }
static unsigned char SendByte(unsigned char v)
{
 unsigned char ack;
 unsigned int bits=v,level;
 /* 2 表示上次电平未知，首位必定写一次，使本函数与总线先前状态无关。 */
 unsigned int previous=2U;
 static const uint32_t dataLevel[2]={0x00020000UL,0x00000002UL};
 /* 八位展开，去掉逐位循环和多余延时；仍保留时钟高低电平时间。
  * 点阵数据里相邻位经常相同，此时 SDA 本来就不翻转，省掉这一次 BSRR 写入：
  * 引脚波形与逐位写入完全一致，只减少寄存器写次数（Proteus 的主要开销）。
  * 该时序用于本工程固定的8MHz时钟，不能直接用于提高主频后的实机。 */
#define SEND_BIT() do { \
 level=(bits>>7)&1U;bits<<=1; \
 if(level!=previous){GPIOB->BSRR=dataLevel[level];previous=level;} \
 __NOP();__NOP();__NOP(); \
 SCL(1); \
 __NOP();__NOP();__NOP();__NOP();__NOP(); \
 SCL(0); \
 } while(0)
 SEND_BIT();SEND_BIT();SEND_BIT();SEND_BIT();
 SEND_BIT();SEND_BIT();SEND_BIT();SEND_BIT();
#undef SEND_BIT
 /* ACK 位释放 SDA；末位已经是高电平时同样可以省略这次写入。 */
 if(previous!=1U)SDA(1);
 PauseBus();SCL(1);PauseBus();ack=(GPIOB->IDR&GPIO_Pin_1)==0;SCL(0);return ack;
}
static void Command(unsigned char c) { StartBus();SendByte(0x78);SendByte(0);SendByte(c);StopBus(); }
/* 一次命令事务设置页与起始列，仅发送发生变化的连续列区间。 */
static void WriteRange(unsigned char page, unsigned char first,
                       unsigned char last, const unsigned char *data)
{
 unsigned int x;
 StartBus();SendByte(0x78);SendByte(0);
 SendByte(0xB0|page);SendByte(first&15U);SendByte(0x10|(first>>4));StopBus();
 StartBus();SendByte(0x78);SendByte(0x40);
 for(x=first;x<=last;x++)SendByte(data[x]);
 StopBus();
}
unsigned char LCD_BusReady(void) { return busReady; }
void LCD_Clear(void)
{
 unsigned char p;
 { unsigned int n; for(n=0;n<sizeof(screen);n++)((volatile unsigned char *)screen)[n]=0; }
 for(p=0;p<8;p++)WriteRange(p,0,127,screen+p*128);
 for(p=0;p<4;p++)lastLines[p][0]=0;
}
void LCD_Init(void)
{
 GPIO_InitTypeDef io;
 static const unsigned char init[]={0xAE,0xD5,0x80,0xA8,0x3F,0xD3,0,0x40,0x8D,0x14,0x20,0x02,0xA1,0xC8,0xDA,0x12,0x81,0xCF,0xD9,0xF1,0xDB,0x40,0xA4,0xA6,0xAF};
 unsigned char i;
 io.GPIO_Pin=GPIO_Pin_0|GPIO_Pin_1;io.GPIO_Mode=GPIO_Mode_Out_OD;io.GPIO_Speed=GPIO_Speed_50MHz;GPIO_Init(GPIOB,&io);
 SDA(1);SCL(1);BSP_DelayMs(30);
 StartBus();busReady=SendByte(0x78);StopBus();
 for(i=0;i<sizeof(init);i++)Command(init[i]);
 LCD_Clear();
}
/* 逐行生成点阵，只刷新变化的页，降低低优先级显示任务的总线开销。 */
void LCD_PrintLine(uint8_t row,const char *text)
{
 const unsigned char *s=(const unsigned char *)text,*bitmap;
 unsigned int code,i,j,x=0,w,k,low,high,middle;
 unsigned int first,last;
 if(row>=4)return;
 /* 明确逐字节比较，兼容本机仿真器的访存行为。 */
 for(k=0;k<63;k++){
  if((unsigned char)lastLines[row][k]!=(unsigned char)text[k])break;
  if(text[k]==0)return;
 }
 for(k=0;k<63 && text[k];k++)lastLines[row][k]=text[k];
 lastLines[row][k]=0;
 for(k=0;k<sizeof(rowBuffer);k++)rowBuffer[k]=0;
 while(*s && x<128){
   code=*s++;
   if(code>=0xE0 && code<0xF0 && s[0] && s[1]){code=((code&15)<<12)|((s[0]&63)<<6)|(s[1]&63);s+=2;}
   bitmap=0;w=8;
   if(code>=32 && code<127)bitmap=asciiFont[code-32];
   else {
    /* 字库按 Unicode 排序，二分查找减少中文整页合成耗时。 */
    w=16;low=0;high=sizeof(hanFont)/sizeof(hanFont[0]);
    while(low<high){
     middle=low+(high-low)/2;
     if(hanFont[middle].code<code)low=middle+1;else high=middle;
    }
    if(low<sizeof(hanFont)/sizeof(hanFont[0]) && hanFont[low].code==code)bitmap=hanFont[low].data;
   }
   if(x+w>128)break;
   if(bitmap)for(j=0;j<2;j++)for(i=0;i<w;i++)rowBuffer[j*128+x+i]=bitmap[j*w+i];
   x+=w;
 }
 for(j=0;j<2;j++){
  first=128;last=0;
  for(k=0;k<128;k++)if(((volatile unsigned char *)screen)[(row*2+j)*128+k]!=rowBuffer[j*128+k]){
   if(first==128)first=k;
   last=k;
  }
  if(first<128){
   if(frameActive){
    for(k=first;k<=last;k++)backBuffer[(row*2+j)*128+k]=rowBuffer[j*128+k];
    dirtyStart[row*2+j]=(unsigned char)first;
    dirtyEnd[row*2+j]=(unsigned char)last;
   }else{
    for(k=first;k<=last;k++)((volatile unsigned char *)screen)[(row*2+j)*128+k]=rowBuffer[j*128+k];
    WriteRange((unsigned char)(row*2+j),(unsigned char)first,(unsigned char)last,screen+(row*2+j)*128);
   }
  }
 }
}
/* 合成阶段不访问屏幕，避免新旧页面同时出现在同一帧。 */
void LCD_BeginFrame(uint8_t pageChange)
{
 unsigned int k;
 /* 后台仅读取本帧写入的脏区，不必每次复制完整 1024 字节。 */
 for(k=0;k<8;k++){dirtyStart[k]=128;dirtyEnd[k]=0;}
 hideDuringFlush=pageChange;
 frameActive=1;
}

void LCD_SetTransferYield(void (*yieldFunction)(void))
{
 transferYield=yieldFunction;
}
uint32_t LCD_TransferYieldCount(void) { return transferYieldCount; }

/* ---- 后台画布与图形绘制原语 ----
 * 全部只改后台缓冲，由 LCD_CanvasEnd 统一比较并增量发送，
 * 因此一帧只送出真正变化的字节，不随界面元素数量线性增长。
 * 坐标以像素为单位，原点在左上，x 取 0~127，y 取 0~63。 */
void LCD_CanvasBegin(uint8_t pageChange)
{
    unsigned int page,column;
    LCD_BeginFrame(pageChange);
    for(page=0;page<8;page++){
        for(column=0;column<128;column++)((volatile unsigned char *)backBuffer)[page*128U+column]=0U;
        dirtyStart[page]=0U;
        dirtyEnd[page]=127U;
    }
}
void LCD_CanvasEnd(void) { LCD_EndFrame(); }

/* 填充/清除矩形。高度跨页时逐行按位处理，因此 h 不要求是 8 的整数倍。 */
void LCD_FillRect(uint8_t x,uint8_t y,uint8_t w,uint8_t h,uint8_t on)
{
    unsigned int row,column,page,mask,index;
    if(x>=128U || y>=64U)return;
    if((unsigned int)x+w>128U)w=(uint8_t)(128U-x);
    if((unsigned int)y+h>64U)h=(uint8_t)(64U-y);
    for(row=y;row<(unsigned int)y+h;row++){
        page=row>>3;mask=1U<<(row&7U);
        for(column=0;column<w;column++){
            index=page*128U+x+column;
            if(on!=0U)((volatile unsigned char *)backBuffer)[index]|=(unsigned char)mask;
            else ((volatile unsigned char *)backBuffer)[index]&=(unsigned char)~mask;
        }
    }
}

/* 反白矩形：背景为亮时用于挖出暗色文字或高亮当前项。 */
void LCD_InvertRect(uint8_t x,uint8_t y,uint8_t w,uint8_t h)
{
    unsigned int row,column,page,mask,index;
    if(x>=128U || y>=64U)return;
    if((unsigned int)x+w>128U)w=(uint8_t)(128U-x);
    if((unsigned int)y+h>64U)h=(uint8_t)(64U-y);
    for(row=y;row<(unsigned int)y+h;row++){
        page=row>>3;mask=1U<<(row&7U);
        for(column=0;column<w;column++){
            index=page*128U+x+column;
            ((volatile unsigned char *)backBuffer)[index]^=(unsigned char)mask;
        }
    }
}

/* 单色位图。每行占 (w+7)/8 字节，高位在左，用于图标与自定义图形。 */
void LCD_DrawBitmap(uint8_t x,uint8_t y,uint8_t w,uint8_t h,const unsigned char *bits)
{
    unsigned int row,column,page,mask,index;
    unsigned int stride=(w+7U)/8U;
    if(bits==0 || x>=128U || y>=64U)return;
    for(row=0;row<h;row++){
        if((unsigned int)y+row>=64U)break;
        page=(y+row)>>3;mask=1U<<((y+row)&7U);
        for(column=0;column<w;column++){
            unsigned char byte=bits[row*stride+(column>>3)];
            if((byte&(0x80U>>(column&7U)))==0U)continue;
            if((unsigned int)x+column>=128U)break;
            index=page*128U+x+column;
            ((volatile unsigned char *)backBuffer)[index]|=(unsigned char)mask;
        }
    }
}

/* 取一个字符的字模，返回宽度；找不到字形时返回空指针。
 * 与 LCD_PrintLine 内部的解码保持一致，单独写一份是为了不牵动已通过回归的整行绘制。 */
static const unsigned char *CanvasGlyph(const unsigned char **cursor,unsigned int *w)
{
    const unsigned char *s=*cursor,*bitmap=0;
    unsigned int code=*s++,low,high,middle;
    if(code>=0xE0 && code<0xF0 && s[0]!=0 && s[1]!=0){
        code=((code&15U)<<12)|((s[0]&63U)<<6)|(s[1]&63U);s+=2;
    }
    *cursor=s;
    *w=8U;
    if(code>=32U && code<127U){bitmap=asciiFont[code-32U];return bitmap;}
    *w=16U;
    low=0U;high=sizeof(hanFont)/sizeof(hanFont[0]);
    while(low<high){
        middle=low+(high-low)/2U;
        if(hanFont[middle].code<code)low=middle+1U;else high=middle;
    }
    if(low<sizeof(hanFont)/sizeof(hanFont[0]) && hanFont[low].code==code)bitmap=hanFont[low].data;
    return bitmap;
}

/* 在指定位置写字。y 必须是 8 的整数倍（16×16 字模整页对齐）。
 * invert 为 0 时覆盖该字格，为 1 时按位取反，用于在亮条上压出暗色文字。 */
static void CanvasTextAt(uint8_t x,uint8_t y,const char *text,uint8_t invert)
{
    const unsigned char *s=(const unsigned char *)text,*bitmap;
    unsigned int width,page,column,value,i;
    if(y>=64U || x>=128U)return;
    page=y>>3;
    while(*s && x<128U){
        bitmap=CanvasGlyph(&s,&width);
        if(bitmap && (unsigned int)x+width<=128U){
            for(column=0;column<width;column++){
                for(i=0;i<2U;i++){
                    unsigned int target=page+i;
                    if(target>=8U)break;
                    value=bitmap[i*width+column];
                    if(invert!=0U)value=(~value)&0xFFU;
                    ((volatile unsigned char *)backBuffer)[target*128U+x+column]=(unsigned char)value;
                }
            }
        }
        x=(uint8_t)(x+width);
    }
}
void LCD_DrawText(uint8_t x,uint8_t y,const char *text) { CanvasTextAt(x,y,text,0U); }
void LCD_DrawTextInvert(uint8_t x,uint8_t y,const char *text) { CanvasTextAt(x,y,text,1U); }

/* 像素宽度：汉字 16、英数 8，供排版判断是否还能放下。 */
unsigned int LCD_TextWidth(const char *text)
{
    const unsigned char *s=(const unsigned char *)text;
    unsigned int w,total=0U;
    while(*s){
        (void)CanvasGlyph(&s,&w);
        total+=w;
    }
    return total;
}


/* SSD1306 没有第二块全屏显存；换页传输期间关闭显示，完成后统一点亮。
 * 普通数字局部更新不关闭显示，避免连续刷新导致闪烁。 */
void LCD_EndFrame(void)
{
 unsigned int page,k,first,last,next,offset,chunkFirst,chunkLast,sent=0;
 unsigned char changed=0;
 for(page=0;page<8;page++)if(dirtyStart[page]<128)changed=1;
 if(changed){
  if(hideDuringFlush)Command(0xAE);
  for(page=0;page<8;page++)if(dirtyStart[page]<128){
   offset=page*128;
   k=dirtyStart[page];
   while(k<=dirtyEnd[page]){
    while(k<=dirtyEnd[page] && ((volatile unsigned char *)screen)[offset+k]==backBuffer[offset+k])++k;
    if(k>dirtyEnd[page])break;
    first=last=k++;
    /* 每个区间有7字节寻址开销；较短空隙合并，长空隙跳过。 */
    while(k<=dirtyEnd[page]){
     next=k;
     while(next<=dirtyEnd[page] && ((volatile unsigned char *)screen)[offset+next]==backBuffer[offset+next])++next;
     if(next>dirtyEnd[page] || next-last>8U)break;
     last=next;k=next+1U;
    }
    for(k=first;k<=last;k++)((volatile unsigned char *)screen)[offset+k]=backBuffer[offset+k];
    if(!transferYield)WriteRange((unsigned char)page,(unsigned char)first,(unsigned char)last,screen+offset);
    else {
    chunkFirst=first;
    while(chunkFirst<=last){
     chunkLast=chunkFirst+LCD_TRANSFER_CHUNK_BYTES-sent-1U;
     if(chunkLast>last)chunkLast=last;
     WriteRange((unsigned char)page,(unsigned char)chunkFirst,(unsigned char)chunkLast,screen+offset);
     sent+=chunkLast-chunkFirst+1U;
     chunkFirst=chunkLast+1U;
     /* WriteRange 已发送 STOP、释放总线，此处才允许任务阻塞。
      * 跨脏区累计最多32点阵字节，避免短区间连续发送仍形成长突发。 */
     if(sent>=LCD_TRANSFER_CHUNK_BYTES){
      if(transferYield){++transferYieldCount;transferYield();}
      sent=0;
     }
    }
    }
   }
  }
  if(hideDuringFlush)Command(0xAF);
 }
 frameActive=0;
}

void LCD_SetCursor(uint8_t row,uint8_t column) { (void)column;cursorRow=row;textBuffer[0]=0; }
void LCD_WriteChar(char value) { unsigned int n=strlen(textBuffer);if(n<sizeof(textBuffer)-1){textBuffer[n]=value;textBuffer[n+1]=0;}LCD_PrintLine(cursorRow,textBuffer); }
void LCD_WriteString(const char *text) { LCD_PrintLine(cursorRow,text); }
void LCD_Printf(uint8_t row,const char *format,...){char b[64];va_list args;va_start(args,format);vsnprintf(b,sizeof(b),format,args);va_end(args);LCD_PrintLine(row,b);}
