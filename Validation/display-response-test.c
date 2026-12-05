#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "oled_font.h"
#include "lcd1602.h"
static unsigned char screen[1024];
static volatile unsigned char rowBuffer[256];
static char lastLines[4][64];
static volatile unsigned char backBuffer[1024];
static unsigned char dirtyStart[8],dirtyEnd[8],frameActive,hideDuringFlush;
static void (*transferYield)(void);
static volatile uint32_t transferYieldCount;
static unsigned char displayOn=1;
static unsigned commandCount;
static void Command(unsigned char value){assert(value==0xAE || value==0xAF);displayOn=(value==0xAF);++commandCount;}

static unsigned char ram[1024];
static unsigned count;
static unsigned rangeCount;
static void WriteRange(unsigned char page,unsigned char first,unsigned char last,const unsigned char *data){unsigned x;++rangeCount;if(frameActive && transferYield)assert(last-first+1<=LCD_TRANSFER_CHUNK_BYTES);if(frameActive && hideDuringFlush)assert(displayOn==0);for(x=first;x<=last;x++){ram[page*128+x]=data[x];++count;}}
/* CURRENT_LCD_PRINT_LINE */
static unsigned lastYieldBytes;
static void TestYield(void){assert(frameActive);if(hideDuringFlush)assert(!displayOn);assert(count-lastYieldBytes==LCD_TRANSFER_CHUNK_BYTES);lastYieldBytes=count;}
int main(void){
 unsigned before;unsigned char expected[1024];
 for(before=1;before<sizeof(hanFont)/sizeof(hanFont[0]);++before)assert(hanFont[before-1].code<hanFont[before].code);
 LCD_PrintLine(0,"RPM 450");before=count;
 LCD_PrintLine(0,"RPM 450");assert(count==before);puts("unchanged text: zero transmitted bytes PASS");
 LCD_PrintLine(0,"RPM 451");printf("one digit update: %u pixel bytes (old driver: 256)\n",count-before);assert(count-before<32);
 LCD_PrintLine(0,"R");memcpy(expected,ram,1024);
 memset(screen,0,1024);memset(ram,0,1024);memset(lastLines,0,sizeof(lastLines));LCD_PrintLine(0,"R");assert(memcmp(expected,ram,1024)==0);puts("shorter text clears old pixels PASS");
 LCD_PrintLine(1,"ABCDEFGH");LCD_PrintLine(1,"1");memcpy(expected,ram,1024);
 memset(screen,0,1024);memset(ram,0,1024);memset(lastLines,0,sizeof(lastLines));LCD_PrintLine(0,"R");LCD_PrintLine(1,"1");assert(memcmp(expected,ram,1024)==0);puts("partial update matches fresh rendering PASS");
 before=count;lastYieldBytes=count;LCD_SetTransferYield(TestYield);
 LCD_BeginFrame(1);
 LCD_PrintLine(0,"NEW PAGE");LCD_PrintLine(1,"SECOND ROW");
 assert(count==before && displayOn==1 && commandCount==0);
 LCD_EndFrame();assert(count>before && displayOn==1 && commandCount==2);
 assert(LCD_TransferYieldCount()==(count-before)/LCD_TRANSFER_CHUNK_BYTES);
 puts("32-byte transactions; yield budget spans dirty ranges; callback before display-on PASS");
 puts("page composed before transmission; display restored after flush PASS");
 before=commandCount;lastYieldBytes=count;LCD_BeginFrame(0);LCD_PrintLine(0,"NEW PAGF");LCD_EndFrame();
 assert(displayOn==1 && commandCount==before);puts("numeric/local update keeps display on PASS");
 /* 连续切换不同页面，检查未复制的后台区域不会泄漏上一次内容。 */
 {
  unsigned iteration,row;char text[32];
  for(iteration=0;iteration<150;++iteration){
   lastYieldBytes=count;
   LCD_BeginFrame(iteration%3==0);
   for(row=0;row<4;++row){snprintf(text,sizeof(text),"%u/%u %s",iteration,row,iteration%2?"A":"LONG VALUE");LCD_PrintLine(row,text);}
   LCD_EndFrame();memcpy(expected,ram,sizeof(expected));
   memset(screen,0,sizeof(screen));memset(ram,0,sizeof(ram));memset(lastLines,0,sizeof(lastLines));
   for(row=0;row<4;++row){snprintf(text,sizeof(text),"%u/%u %s",iteration,row,iteration%2?"A":"LONG VALUE");LCD_PrintLine(row,text);}
   assert(memcmp(expected,ram,sizeof(expected))==0);
  }
  puts("150 sparse frame transitions match fresh rendering PASS");
 }
 before=LCD_TransferYieldCount();LCD_SetTransferYield(0);LCD_BeginFrame(1);LCD_PrintLine(0,"NO SCHEDULER CALLBACK");LCD_EndFrame();assert(LCD_TransferYieldCount()==before);puts("unregistered callback never waits (startup-safe) PASS");
 return 0;
}
