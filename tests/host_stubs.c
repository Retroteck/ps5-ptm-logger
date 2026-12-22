#include <stdint.h>
static int counter=0;
int sceKernelGetCpuTemperature(int *out){*out=63+counter%7;counter++;return 0;}
int sceKernelGetSocSensorTemperature(int sensor, int *out){*out=57+sensor/3+counter%5;return 0;}
int sceKernelGetCurrentFanDuty(uint16_t *out,uint64_t *chassis){*out=220+(uint16_t)(counter%20);*chassis=0;return 0;}
