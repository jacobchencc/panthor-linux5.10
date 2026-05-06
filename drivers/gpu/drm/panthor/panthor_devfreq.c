// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2019 Collabora ltd. */

#include <linux/clk.h>
#include <linux/devfreq.h>
#include <linux/devfreq_cooling.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>

#include <drm/drm_managed.h>

#include "panthor_devfreq.h"
#include "panthor_device.h"

/*
 * How long pm runtime should wait in milliseconds before suspending GPU
 */
#define AUTO_SUSPEND_DELAY (100)

/**
 * struct panthor_devfreq - Device frequency management
 */
struct panthor_devfreq {
	/** @devfreq: devfreq device. */
	struct devfreq *devfreq;

#if IS_ENABLED(CONFIG_REGULATOR)
	struct regulator *regulator[4];
	unsigned int nr_regulators;
#endif
	/** @gov_data: Governor data. */
	struct devfreq_simple_ondemand_data gov_data;

	/** @busy_time: Busy time. */
	ktime_t busy_time;

	/** @idle_time: Idle time. */
	ktime_t idle_time;

	/** @time_last_update: Last update time. */
	ktime_t time_last_update;

	/** @last_busy_state: True if the GPU was busy last time we updated the state. */
	bool last_busy_state;

	/*
	 * @lock: Lock used to protect busy_time, idle_time, time_last_update and
	 * last_busy_state.
	 *
	 * These fields can be accessed concurrently by panthor_devfreq_get_dev_status()
	 * and panthor_devfreq_record_{busy,idle}().
	 */
	spinlock_t lock;

	struct monitor_dev_info *mdev_info;
	struct rockchip_opp_info opp_info;
	struct opp_table *opp_table;
};

#ifdef CONFIG_ARCH_ROCKCHIP_PM
static struct monitor_dev_profile mali_mdevp = {
	.type = MONITOR_TYPE_DEV,
	.low_temp_adjust = rockchip_monitor_dev_low_temp_adjust,
	.high_temp_adjust = rockchip_monitor_dev_high_temp_adjust,
	.update_volt = rockchip_monitor_check_rate_volt,
};
#endif

static int rk3588_gpu_get_soc_info(struct device *dev, struct device_node *np,
			       int *bin, int *process)
{
	int ret = 0;
	u8 value = 0;

	if (!bin)
		return 0;

	if (of_property_match_string(np, "nvmem-cell-names",
				     "specification_serial_number") >= 0) {
		ret = rockchip_nvmem_cell_read_u8(np,
						  "specification_serial_number",
						  &value);
		if (ret) {
			dev_err(dev,
				"Failed to get specification_serial_number\n");
			return ret;
		}
		/* RK3588M */
		if (value == 0xd)
			*bin = 1;
		/* RK3588J */
		else if (value == 0xa)
			*bin = 2;
	}
	if (of_property_match_string(np, "nvmem-cell-names", "customer_demand") >= 0) {
		ret = rockchip_nvmem_cell_read_u8(np, "customer_demand", &value);
		if (ret) {
			dev_err(dev, "Failed to get customer_demand\n");
			return ret;
		}
		if (value == 0x3)
			*bin = 4;
	}
	if (*bin < 0)
		*bin = 0;
	dev_info(dev, "bin=%d\n", *bin);

	return ret;
}

static int rk3588_gpu_set_soc_info(struct device *dev, struct device_node *np,
			       int bin, int process, int volt_sel)
{
	struct opp_table *opp_table;
	u32 supported_hw[2];

	if (volt_sel < 0)
		return 0;
	if (bin < 0)
		bin = 0;

	if (!of_property_read_bool(np, "rockchip,supported-hw"))
		return 0;

	/* SoC Version */
	supported_hw[0] = BIT(bin);
	/* Speed Grade */
	supported_hw[1] = BIT(volt_sel);
	opp_table = dev_pm_opp_set_supported_hw(dev, supported_hw, 2);
	if (IS_ERR(opp_table)) {
		dev_err(dev, "failed to set supported opp\n");
		return PTR_ERR(opp_table);
	}

	return 0;
}

static int rk3588_gpu_set_read_margin(struct device *dev,
				      struct rockchip_opp_info *opp_info,
				      u32 rm)
{
	int ret = 0;
	u32 val;

	if (!opp_info->grf || !opp_info->volt_rm_tbl)
		return 0;
	if (rm == opp_info->current_rm || rm == UINT_MAX)
		return 0;

	dev_dbg(dev, "set rm to %d\n", rm);

	ret = regmap_read(opp_info->grf, 0x24, &val);
	if (ret < 0) {
		dev_err(dev, "failed to get rm from 0x24\n");
		return ret;
	}
	val &= ~0x1c;
	regmap_write(opp_info->grf, 0x24, val | (rm << 2));

	ret = regmap_read(opp_info->grf, 0x28, &val);
	if (ret < 0) {
		dev_err(dev, "failed to get rm from 0x28\n");
		return ret;
	}
	val &= ~0x1c;
	regmap_write(opp_info->grf, 0x28, val | (rm << 2));

	opp_info->current_rm = rm;

	return 0;
}

static const struct rockchip_opp_data rk3588_gpu_opp_data = {
	.get_soc_info = rk3588_gpu_get_soc_info,
	.set_soc_info = rk3588_gpu_set_soc_info,
	.set_read_margin = rk3588_gpu_set_read_margin,
};

static const struct of_device_id rockchip_mali_of_match[] = {
	{
		.compatible = "rockchip,rk3588",
		.data = (void *)&rk3588_gpu_opp_data,
	},
	{},
};

int rk_init_opp_table(struct panthor_device *ptdev)
{
	struct panthor_devfreq *pdevfreq = ptdev->devfreq;
	rockchip_get_opp_data(rockchip_mali_of_match, &pdevfreq->opp_info);

	return rockchip_init_opp_table(ptdev->base.dev, &pdevfreq->opp_info,
				       "gpu_leakage", "mali");
}

void rk_uninit_opp_table(struct panthor_device *ptdev)
{
	struct panthor_devfreq *pdevfreq = ptdev->devfreq;
	rockchip_uninit_opp_table(ptdev->base.dev, &pdevfreq->opp_info);
}

int panthor_devfreq_opp_helper(struct dev_pm_set_opp_data *data)
{
	struct device *dev = data->dev;
	struct dev_pm_opp_supply *old_supply_vdd = &data->old_opp.supplies[0];
	struct dev_pm_opp_supply *new_supply_vdd = &data->new_opp.supplies[0];
	struct regulator *vdd_reg = data->regulators[0];
	struct dev_pm_opp_supply *old_supply_mem;
	struct dev_pm_opp_supply *new_supply_mem;
	struct regulator *mem_reg;
	struct clk *clk = data->clk;
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	struct rockchip_opp_info *opp_info = &ptdev->devfreq->opp_info;
	unsigned long old_freq = data->old_opp.rate;
	unsigned long new_freq = data->new_opp.rate;
	unsigned int reg_count = data->regulator_count;
	bool is_set_rm = true;
	bool is_set_clk = true;
	u32 target_rm = UINT_MAX;
	int ret = 0;

	if (reg_count > 1) {
		old_supply_mem = &data->old_opp.supplies[1];
		new_supply_mem = &data->new_opp.supplies[1];
		mem_reg = data->regulators[1];
	}

	if (!pm_runtime_active(dev)) {
		is_set_rm = false;
		if (opp_info->scmi_clk)
			is_set_clk = false;
	}

	ret = clk_bulk_prepare_enable(opp_info->num_clks,  opp_info->clks);
	if (ret) {
		dev_err(dev, "failed to enable opp clks\n");
		return ret;
	}
	rockchip_get_read_margin(dev, opp_info, new_supply_vdd->u_volt,
				 &target_rm);

	/* Change frequency */
	dev_dbg(dev, "switching OPP: %lu Hz --> %lu Hz\n", old_freq, new_freq);
	/* Scaling up? Scale voltage before frequency */
	if (new_freq >= old_freq) {
		rockchip_set_intermediate_rate(dev, opp_info, clk, old_freq,
					       new_freq, true, is_set_clk);
		if (reg_count > 1) {
			ret = regulator_set_voltage(mem_reg,
						    new_supply_mem->u_volt,
						    INT_MAX);
			if (ret) {
				dev_err(dev, "failed to set volt %lu uV for mem reg\n",
					new_supply_mem->u_volt);
				goto restore_voltage;
			}
		}
		ret = regulator_set_voltage(vdd_reg, new_supply_vdd->u_volt,
					    INT_MAX);
		if (ret) {
			dev_err(dev, "failed to set volt %lu uV for vdd reg\n",
				new_supply_vdd->u_volt);
			goto restore_voltage;
		}
		rockchip_set_read_margin(dev, opp_info, target_rm, is_set_rm);
		if (is_set_clk && clk_set_rate(clk, new_freq)) {
			ret = -EINVAL;
			dev_err(dev, "failed to set clk rate\n");
			goto restore_rm;
		}
	/* Scaling down? Scale voltage after frequency */
	} else {
		rockchip_set_intermediate_rate(dev, opp_info, clk, old_freq,
					       new_freq, false, is_set_clk);
		rockchip_set_read_margin(dev, opp_info, target_rm, is_set_rm);
		if (is_set_clk && clk_set_rate(clk, new_freq)) {
			ret = -EINVAL;
			dev_err(dev, "failed to set clk rate\n");
			goto restore_rm;
		}
		ret = regulator_set_voltage(vdd_reg, new_supply_vdd->u_volt,
					    INT_MAX);
		if (ret) {
			dev_err(dev, "failed to set volt %lu uV for vdd reg\n",
				new_supply_vdd->u_volt);
			goto restore_freq;
		}
		if (reg_count > 1) {
			ret = regulator_set_voltage(mem_reg,
						    new_supply_mem->u_volt,
						    INT_MAX);
			if (ret) {
				dev_err(dev, "failed to set volt %lu uV for mem reg\n",
					new_supply_mem->u_volt);
				goto restore_voltage;
			}
		}
	}

	clk_bulk_disable_unprepare(opp_info->num_clks, opp_info->clks);

	return 0;

restore_freq:
	if (is_set_clk && clk_set_rate(clk, old_freq))
		dev_err(dev, "failed to restore old-freq %lu Hz\n", old_freq);
restore_rm:
	rockchip_get_read_margin(dev, opp_info, old_supply_vdd->u_volt,
				 &target_rm);
	rockchip_set_read_margin(dev, opp_info, opp_info->target_rm, is_set_rm);
restore_voltage:
	if (reg_count > 1 && old_supply_mem->u_volt)
		regulator_set_voltage(mem_reg, old_supply_mem->u_volt, INT_MAX);
	regulator_set_voltage(vdd_reg, old_supply_vdd->u_volt, INT_MAX);
	clk_bulk_disable_unprepare(opp_info->num_clks, opp_info->clks);

	return ret;
}

static void panthor_devfreq_update_utilization(struct panthor_devfreq *pdevfreq)
{
	ktime_t now, last;

	now = ktime_get();
	last = pdevfreq->time_last_update;

	if (pdevfreq->last_busy_state)
		pdevfreq->busy_time += ktime_sub(now, last);
	else
		pdevfreq->idle_time += ktime_sub(now, last);

	pdevfreq->time_last_update = now;
}

static int panthor_devfreq_target(struct device *dev, unsigned long *freq,
				  u32 flags)
{
	struct dev_pm_opp *opp;
	// struct rockchip_opp_info *opp_info;
	// struct panthor_device *ptdev = dev_get_drvdata(dev);
	// struct panthor_devfreq *pdevfreq = ptdev->devfreq;

	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	dev_pm_opp_put(opp);
	
	return dev_pm_opp_set_rate(dev, *freq);
}

static void panthor_devfreq_reset(struct panthor_devfreq *pdevfreq)
{
	pdevfreq->busy_time = 0;
	pdevfreq->idle_time = 0;
	pdevfreq->time_last_update = ktime_get();
}

static int panthor_devfreq_get_dev_status(struct device *dev,
					  struct devfreq_dev_status *status)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	struct panthor_devfreq *pdevfreq = ptdev->devfreq;
	unsigned long irqflags;

	status->current_frequency = clk_get_rate(ptdev->clks.core);

	spin_lock_irqsave(&pdevfreq->lock, irqflags);

	panthor_devfreq_update_utilization(pdevfreq);

	status->total_time = ktime_to_ns(ktime_add(pdevfreq->busy_time,
						   pdevfreq->idle_time));

	status->busy_time = ktime_to_ns(pdevfreq->busy_time);

	panthor_devfreq_reset(pdevfreq);

	spin_unlock_irqrestore(&pdevfreq->lock, irqflags);

	drm_dbg(&ptdev->base, "busy %lu total %lu %lu %% freq %lu MHz\n",
		status->busy_time, status->total_time,
		status->busy_time / (status->total_time / 100),
		status->current_frequency / 1000 / 1000);

	return 0;
}

static struct devfreq_dev_profile panthor_devfreq_profile = {
	.timer = DEVFREQ_TIMER_DELAYED,
	.polling_ms = 50, /* ~3 frames */
	.target = panthor_devfreq_target,
	.get_dev_status = panthor_devfreq_get_dev_status,
};

/**
 * devfreq_init_freq_table_locked() - Gets the device initial frequency table
 * @gpu_power: Internal GPU power state information
 * @dp: Device frequency profile
 *
 * Updates the frequency profile with the dev init freq table
 *
 * Return: 0 on success else a negative number
 */
static int devfreq_init_freq_table_locked(struct device *dev,
					  struct devfreq_dev_profile *dp)
{
	int count;
	int i = 0;
	unsigned long freq;
	struct dev_pm_opp *opp;

	count = dev_pm_opp_get_opp_count(dev);
	dev_dbg(dev, "opp count = %d", count);

	if (count < 0)
		return count;

	dp->freq_table =
		devm_kmalloc_array(dev, count, sizeof(dp->freq_table[0]), GFP_KERNEL);
	if (!dp->freq_table)
		return -ENOMEM;

	for (i = 0, freq = ULONG_MAX; i < count; i++, freq--) {
		opp = dev_pm_opp_find_freq_floor(dev, &freq);
		if (IS_ERR(opp))
			break;

		dev_pm_opp_put(opp);

		dp->freq_table[i] = freq;
	}

	if (count != i) {
		dev_warn(dev, "Unable to enumerate all OPPs %d!=%d\n", count, i);
	}

	dp->max_state = i;

	return 0;
}

int panthor_devfreq_init(struct panthor_device *ptdev)
{
	/* There's actually 2 regulators (mali and sram), but the OPP core only
	 * supports one.
	 *
	 * We assume the sram regulator is coupled with the mali one and let
	 * the coupling logic deal with voltage updates.
	 */
	struct device *dev = ptdev->base.dev;
	struct panthor_devfreq *pdevfreq;
	unsigned long cur_freq;
#ifdef CONFIG_ARCH_ROCKCHIP_PM
	static const char *const regulator_names[] = { "mali", "mem" };
	int i;
#else
	static const char * const reg_names[] = { "mali", NULL };
	struct dev_pm_opp *opp;
	struct thermal_cooling_device *cooling;
#endif
	int ret;

	dev_err(dev, "%s enter\n", __func__);

	pdevfreq = drmm_kzalloc(&ptdev->base, sizeof(*ptdev->devfreq), GFP_KERNEL);
	if (!pdevfreq)
		return -ENOMEM;

	ptdev->devfreq = pdevfreq;

#if IS_ENABLED(CONFIG_OF)
#ifdef CONFIG_ARCH_ROCKCHIP_PM
#if IS_ENABLED(CONFIG_REGULATOR)
	/* setup regulators */
	for (i = 0; i < ARRAY_SIZE(regulator_names); i++) {
		pdevfreq->regulator[i] = regulator_get_optional(dev, regulator_names[i]);
		if (IS_ERR(pdevfreq->regulator[i])) {
			ret = PTR_ERR(pdevfreq->regulator[i]);
			pdevfreq->regulator[i] = NULL;
			break;
			dev_info(dev, "Continuing without Mali regulator control(%d)\n", ret);
		}
	}
	pdevfreq->nr_regulators = i;
	dev_info(dev, "Module doing Mali regulator control, nr_regulators: %d\n", pdevfreq->nr_regulators);
#endif /* IS_ENABLED(CONFIG_REGULATOR) */

	ret = clk_prepare(ptdev->clks.core);
	if (ret) {
		dev_err(dev, "Failed to prepare core clock %d\n", ret);
		return ret;
	}

	ret = clk_prepare(ptdev->clks.stacks);
	if (ret) {
		dev_err(dev, "Failed to prepare stacks clock %d\n", ret);
		return ret;
	}

	ret = clk_prepare(ptdev->clks.coregroup);
	if (ret) {
		dev_err(dev, "Failed to prepare coregroup clock %d\n", ret);
		return ret;
	}
#if defined(CONFIG_PM_OPP)
	if (pdevfreq->nr_regulators > 0) {
		pdevfreq->opp_table = dev_pm_opp_set_regulators(dev, regulator_names,
							     pdevfreq->nr_regulators);

		if (IS_ERR(pdevfreq->opp_table)) {
			dev_err(dev, "Failed to set regulators\n");
			return 0;
		}
		pdevfreq->opp_table =
			dev_pm_opp_register_set_opp_helper(dev,
							   panthor_devfreq_opp_helper);
		if (IS_ERR(pdevfreq->opp_table)) {
			dev_pm_opp_put_regulators(pdevfreq->opp_table);
			pdevfreq->opp_table = NULL;
			dev_err(dev, "Failed to set opp helper\n");
			return 0;
		}
	}

	ret = rk_init_opp_table(ptdev);
	if (ret)
		dev_err(dev, "Failed to init_opp_table (%d)\n", ret);
	else
		dev_info(dev, "rk opp table initialised from device tree\n");

	clk_unprepare(ptdev->clks.core);
	clk_unprepare(ptdev->clks.stacks);
	clk_unprepare(ptdev->clks.coregroup);
#endif /* CONFIG_PM_OPP */
#else
	ret = devm_pm_opp_set_regulators(dev, reg_names);
	if (ret) {
		if (ret != -EPROBE_DEFER)
			DRM_DEV_ERROR(dev, "Couldn't set OPP regulators\n");

		return ret;
	}

	ret = devm_pm_opp_of_add_table(dev);
	if (ret)
		return ret;
#endif
#else
	pdevfreq->regulator = NULL;
#endif
	spin_lock_init(&pdevfreq->lock);

	panthor_devfreq_reset(pdevfreq);

	cur_freq = clk_get_rate(ptdev->clks.core);

	panthor_devfreq_profile.initial_freq = cur_freq;

#ifdef CONFIG_ARCH_ROCKCHIP_PM

	if (devfreq_init_freq_table_locked(dev, &panthor_devfreq_profile)) {
		dev_err(dev, "devfreq_init_freq_table_locked failed\n");
		return -EFAULT;
	}

	of_property_read_u32(dev->of_node, "upthreshold",
                 &pdevfreq->gov_data.upthreshold);
	of_property_read_u32(dev->of_node, "downdifferential",
                 &pdevfreq->gov_data.downdifferential);
	pdevfreq->devfreq = devfreq_add_device(dev, &panthor_devfreq_profile, "simple_ondemand", &pdevfreq->gov_data);
	if (IS_ERR(pdevfreq->devfreq)) {
		ret = PTR_ERR(pdevfreq->devfreq);
		pdevfreq->devfreq = NULL;
		return ret;
	}
	dev_info(dev, "Added devfreq device\n");

	ret = devfreq_register_opp_notifier(dev, pdevfreq->devfreq);
	if (ret) {
		dev_err(dev, "Failed to register OPP notifier %d\n", ret);
		pdevfreq->devfreq = NULL;
		return ret;
	}

	mali_mdevp.data = pdevfreq->devfreq;
	mali_mdevp.opp_info = &pdevfreq->opp_info;
	pdevfreq->mdev_info = rockchip_system_monitor_register(dev, &mali_mdevp);
	if (IS_ERR(pdevfreq->mdev_info)) {
		dev_dbg(dev, "without system monitor\n");
               pdevfreq->mdev_info = NULL;
	}
#if 0 //IS_ENABLED(CONFIG_DEVFREQ_THERMAL)
	struct device_node *model_node;
	unsigned int dyn_power_coeff = 0;

	of_property_read_u32(dev->of_node, "dynamic-power-coefficient",
			     &dyn_power_coeff);
	model_node = of_get_compatible_child(dev->of_node,
					     "simple-power-model");
	if (model_node) {
		of_node_put(model_node);
		kbdev->model_data =
			rockchip_ipa_power_model_init(kbdev->dev,
						      "gpu_leakage");
		if (IS_ERR_OR_NULL(kbdev->model_data)) {
			kbdev->model_data = NULL;
			if (kbase_dcp->dyn_power_coeff)
				dev_info(kbdev->dev,
					 "only calculate dynamic power\n");
			else
				dev_err(kbdev->dev,
					"failed to initialize power model\n");
		} else {
			kbase_dcp->get_static_power =
				kbase_devfreq_get_static_power;
			if (kbdev->model_data->dynamic_coefficient)
				kbase_dcp->dyn_power_coeff =
					kbdev->model_data->dynamic_coefficient;
		}
	}

	if (kbase_dcp->dyn_power_coeff) {
		kbdev->devfreq_cooling =
			of_devfreq_cooling_register_power(kbdev->dev->of_node,
					kbdev->devfreq,
					kbase_dcp);
		if (IS_ERR(kbdev->devfreq_cooling)) {
			err = PTR_ERR(kbdev->devfreq_cooling);
			dev_err(kbdev->dev, "failed to register cooling device\n");
			goto ipa_init_failed;
		}
	}
#endif

#else
	opp = devfreq_recommended_opp(dev, &cur_freq, 0);
	if (IS_ERR(opp))
		return PTR_ERR(opp);

	/* Regulator coupling only takes care of synchronizing/balancing voltage
	 * updates, but the coupled regulator needs to be enabled manually.
	 *
	 * We use devm_regulator_get_enable_optional() and keep the sram supply
	 * enabled until the device is removed, just like we do for the mali
	 * supply, which is enabled when dev_pm_opp_set_opp(dev, opp) is called,
	 * and disabled when the opp_table is torn down, using the devm action.
	 *
	 * If we really care about disabling regulators on suspend, we should:
	 * - use devm_regulator_get_optional() here
	 * - call dev_pm_opp_set_opp(dev, NULL) before leaving this function
	 *   (this disables the regulator passed to the OPP layer)
	 * - call dev_pm_opp_set_opp(dev, NULL) and
	 *   regulator_disable(ptdev->regulators.sram) in
	 *   panthor_devfreq_suspend()
	 * - call dev_pm_opp_set_opp(dev, default_opp) and
	 *   regulator_enable(ptdev->regulators.sram) in
	 *   panthor_devfreq_resume()
	 *
	 * But without knowing if it's beneficial or not (in term of power
	 * consumption), or how much it slows down the suspend/resume steps,
	 * let's just keep regulators enabled for the device lifetime.
	 */
	ret = devm_regulator_get_enable_optional(dev, "sram");
	if (ret && ret != -ENODEV) {
		if (ret != -EPROBE_DEFER)
			DRM_DEV_ERROR(dev, "Couldn't retrieve/enable sram supply\n");
		return ret;
	}

	// /*
	//  * Set the recommend OPP this will enable and configure the regulator
	//  * if any and will avoid a switch off by regulator_late_cleanup()
	//  */
	// ret = dev_pm_opp_set_opp(dev, opp);
	// if (ret) {
	// 	DRM_DEV_ERROR(dev, "Couldn't set recommended OPP\n");
	// 	return ret;
	// }

	dev_pm_opp_put(opp);

	if (devfreq_init_freq_table_locked(dev, &panthor_devfreq_profile)) {
		dev_err(dev, "devfreq_init_freq_table_locked failed\n");
		return -EFAULT;
	}

	/*
	 * Setup default thresholds for the simple_ondemand governor.
	 * The values are chosen based on experiments.
	 */
	pdevfreq->gov_data.upthreshold = 45;
	pdevfreq->gov_data.downdifferential = 5;
	pdevfreq->devfreq = devm_devfreq_add_device(dev, &panthor_devfreq_profile,
						    DEVFREQ_GOV_SIMPLE_ONDEMAND,
						    &pdevfreq->gov_data);
	if (IS_ERR(pdevfreq->devfreq)) {
		DRM_DEV_ERROR(dev, "Couldn't initialize GPU devfreq\n");
		ret = PTR_ERR(pdevfreq->devfreq);
		pdevfreq->devfreq = NULL;
		return ret;
	}

	cooling = devfreq_cooling_em_register(pdevfreq->devfreq, NULL);
	if (IS_ERR(cooling))
		DRM_DEV_INFO(dev, "Failed to register cooling device\n");
#endif
	dev_err(dev, "%s exit\n", __func__);
	return 0;
}

int panthor_devfreq_resume(struct panthor_device *ptdev)
{
	struct panthor_devfreq *pdevfreq = ptdev->devfreq;
#ifdef CONFIG_ARCH_ROCKCHIP_PM
	int i;
	int ret;
#endif

	dev_dbg(ptdev->base.dev, "%s enter\n", __func__);

	if (!pdevfreq->devfreq)
		return 0;

	dev_dbg(ptdev->base.dev, "%s enable regulator\n", __func__);
#ifdef CONFIG_ARCH_ROCKCHIP_PM
	for (i = 0; i < pdevfreq->nr_regulators; i++) {
		if (pdevfreq->regulator[i]) {
			// if (regulator_is_enabled(pdevfreq->regulator[i]) <= 0) {
				dev_dbg(ptdev->base.dev, "enable regulator %d\n", i);
				ret = regulator_enable(pdevfreq->regulator[i]);
				if (ret)
					dev_err(ptdev->base.dev, "Couldn't power on regulator %d\n", i);
			// } else {
			// 	dev_info(ptdev->base.dev, "regulator %d already enabled\n", i);
			// }
		}
	}

	// ret = pm_runtime_get_sync(ptdev->base.dev);
	// if (ret < 0) {
	// 	dev_err(ptdev->base.dev, "failed to runtime resume device: %d.", ret);
	// 	return ret;
	// } else if (ret == 1) { 
	// 	dev_info(ptdev->base.dev, "chip has NOT been powered off, no need to re-init.");
	// }
#endif

	panthor_devfreq_reset(pdevfreq);

	dev_dbg(ptdev->base.dev, "%s exit\n", __func__);

	return devfreq_resume_device(pdevfreq->devfreq);
}

int panthor_devfreq_suspend(struct panthor_device *ptdev)
{
	struct panthor_devfreq *pdevfreq = ptdev->devfreq;
#ifdef CONFIG_ARCH_ROCKCHIP_PM
	// struct rockchip_opp_info *opp_info;
	int i, ret;
#endif
	dev_dbg(ptdev->base.dev, "%s enter\n", __func__);

	if (!pdevfreq->devfreq)
		return 0;

#ifdef CONFIG_ARCH_ROCKCHIP_PM

	for (i = 0; i < pdevfreq->nr_regulators; i++) {
		if (pdevfreq->regulator[i]) {
			if (regulator_is_enabled(pdevfreq->regulator[i]) > 0) {
				dev_dbg(ptdev->base.dev, "disable regulator %d\n", i);
				ret = regulator_disable(pdevfreq->regulator[i]);
				if (ret)
					dev_err(ptdev->base.dev, "Couldn't power off regulator %d\n", i);
			} else {
				dev_info(ptdev->base.dev, "regulator %d already disabled\n", i);
			}
		}
	}

	// opp_info = &pdevfreq->opp_info;
	// rockchip_opp_dvfs_lock(opp_info);
	// if (pm_runtime_enabled(ptdev->base.dev)) {
	// 	dev_dbg(ptdev->base.dev, "to put_sync_suspend mali_dev.");
	// 	pm_runtime_put_sync_suspend(ptdev->base.dev);
	// }
	// rockchip_opp_dvfs_unlock(opp_info);

#endif
	dev_dbg(ptdev->base.dev, "%s exit\n", __func__);

	return devfreq_suspend_device(pdevfreq->devfreq);
}

void panthor_devfreq_record_busy(struct panthor_device *ptdev)
{
	struct panthor_devfreq *pdevfreq = ptdev->devfreq;
	unsigned long irqflags;

	if (!pdevfreq->devfreq)
		return;

	spin_lock_irqsave(&pdevfreq->lock, irqflags);

	panthor_devfreq_update_utilization(pdevfreq);
	pdevfreq->last_busy_state = true;

	spin_unlock_irqrestore(&pdevfreq->lock, irqflags);
}

void panthor_devfreq_record_idle(struct panthor_device *ptdev)
{
	struct panthor_devfreq *pdevfreq = ptdev->devfreq;
	unsigned long irqflags;

	if (!pdevfreq->devfreq)
		return;

	spin_lock_irqsave(&pdevfreq->lock, irqflags);

	panthor_devfreq_update_utilization(pdevfreq);
	pdevfreq->last_busy_state = false;

	spin_unlock_irqrestore(&pdevfreq->lock, irqflags);
}
