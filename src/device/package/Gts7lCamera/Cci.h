// CCI：相机专用的 I2C。两个控制器，各有两路。用查询方式等待完成
#pragma once
#include "CameraPower.h"

bool cci_open();                       // 供电和时钟打开之后调用
void cci_close();
bool sensor_read(const sensor &s, uint16_t address, unsigned bytes, uint16_t *value);
bool sensor_write_register(const sensor &s, uint16_t address, uint16_t value, unsigned bytes);
bool sensor_write_table(const sensor &s, const sensor_write *table, unsigned count);
