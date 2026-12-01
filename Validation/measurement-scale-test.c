#include <assert.h>
#include <stdio.h>
#include "measurement_scale.h"
int main(void)
{
    unsigned percent, raw, value, previous=0;
    for (percent=0;percent<=100;++percent) {
        raw=(percent*4095U+50U)/100U;
        value=Measurement_Percent(Measurement_FromAdc((uint16_t)raw));
        assert(value==percent);
    }
    for(raw=0;raw<=4095;++raw) {
        value=Measurement_FromAdc((uint16_t)raw);
        assert(value>=previous && value<=1000U);
        previous=value;
    }
    assert(Measurement_Percent(394)==39);
    assert(Measurement_Percent(395)==40);
    assert(Measurement_Percent(999)==100);
    puts("all integer percentages 0..100, all ADC codes, rounding boundaries PASS");
    return 0;
}
