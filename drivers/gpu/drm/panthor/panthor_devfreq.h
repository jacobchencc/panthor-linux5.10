/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2019 Collabora ltd. */

#ifndef __PANTHOR_DEVFREQ_H__
#define __PANTHOR_DEVFREQ_H__

#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/nvmem-consumer.h>
#include <linux/soc/rockchip/pvtm.h>
#include <soc/rockchip/rockchip_opp_select.h>
#include <soc/rockchip/rockchip_system_monitor.h>

struct devfreq;
struct thermal_cooling_device;

struct panthor_device;
struct panthor_devfreq;

#define CONFIG_ARCH_ROCKCHIP_PM 1

int panthor_devfreq_init(struct panthor_device *ptdev);

int panthor_devfreq_resume(struct panthor_device *ptdev);
int panthor_devfreq_suspend(struct panthor_device *ptdev);

void panthor_devfreq_record_busy(struct panthor_device *ptdev);
void panthor_devfreq_record_idle(struct panthor_device *ptdev);

#endif /* __PANTHOR_DEVFREQ_H__ */
