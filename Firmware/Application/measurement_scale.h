#ifndef MEASUREMENT_SCALE_H
#define MEASUREMENT_SCALE_H
#include <stdint.h>

/* ADC 与界面均四舍五入，避免两次向下取整使整数百分比少显示 1。 */
static __inline uint16_t Measurement_FromAdc(uint16_t raw)
{
    return (uint16_t)(((uint32_t)raw * 1000U + 2047U) / 4095U);
}

static __inline uint16_t Measurement_Percent(uint16_t permille)
{
    return (uint16_t)((permille + 5U) / 10U);
}
#endif
