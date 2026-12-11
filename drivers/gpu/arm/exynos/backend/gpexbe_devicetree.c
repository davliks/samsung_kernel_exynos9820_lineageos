/* SPDX-License-Identifier: GPL-2.0 */

/*
 * (C) COPYRIGHT 2021 Samsung Electronics Inc. All rights reserved.
 *
 * This program is free software and is provided to you under the terms of the
 * GNU General Public License version 2 as published by the Free Software
 * Foundation, and any use by you of this program is subject to the terms
 * of such GNU licence.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, you can access it online at
 * http://www.gnu.org/licenses/gpl-2.0.html.
 */

#include <linux/device.h>
#include <linux/of.h>
#include <linux/sysfs.h>
#include <linux/slab.h>
#include <soc/samsung/cal-if.h>

#include <gpex_utils.h>
#include <gpexbe_devicetree.h>

#define CPU_MAX INT_MAX
#define G3D_MAX_CAL_LV 48
static gpu_dt dt_info;
static struct _dt_clock_item *clock_table;
static struct _dt_clqos_item *clqos_table;

static int gpexbe_devicetree_read_u32(const char *of_string, u32 *of_data)
{
	int ret = 0;

	if (!of_string || !of_data) {
		GPU_LOG(MALI_EXYNOS_ERROR, "NULL: failed to get item from dt\n");
		return -EINVAL;
	}

	ret = of_property_read_u32(dt_info.dev->of_node, of_string, of_data);

	if (ret) {
		GPU_LOG(MALI_EXYNOS_ERROR,
			"%s: failed to get item from dt. Data will be set to 0.\n", of_string);
		*of_data = 0;
	}

	return ret;
}

/* TODO: document in the interface header. Return value same as of_property_read_string */
static int gpexbe_devicetree_read_string(const char *of_string, const char **of_data)
{
	int ret = 0;

	if (!of_string || !of_data) {
		GPU_LOG(MALI_EXYNOS_ERROR, "NULL: failed to get item from dt\n");
		return -EINVAL;
	}

	ret = of_property_read_string(dt_info.dev->of_node, of_string, of_data);
	if (ret) {
		GPU_LOG(MALI_EXYNOS_ERROR,
			"%s: failed to get item from dt. Data will be set to NULL.\n", of_string);
		*of_data = NULL;
	}

	return ret;
}

static int gpexbe_devicetree_read_u32_array(const char *of_string, int *of_data, int sz)
{
	int ret = 0;

	if (!of_string || !of_data || sz < 0) {
		GPU_LOG(MALI_EXYNOS_ERROR, "NULL: failed to get item from dt. Invalid params\n");
		return -EINVAL;
	}

	ret = of_property_read_u32_array(dt_info.dev->of_node, of_string, of_data, sz);

	if (ret)
		GPU_LOG(MALI_EXYNOS_ERROR, "%s: failed to get item from dt (u32 array)\n",
			of_string);

	return ret;
}

static int read_interactive_info_array(void)
{
	int interactive_info[3] = { 0, 0, 0 };

	gpexbe_devicetree_read_u32_array("interactive_info", interactive_info, 3);

	/* TODO: change default value to something more sensible */
	dt_info.interactive_info.highspeed_clock =
		interactive_info[0] == 0 ? 500 : (u32)interactive_info[0];
	dt_info.interactive_info.highspeed_load =
		interactive_info[1] == 0 ? 100 : (u32)interactive_info[1];
	dt_info.interactive_info.highspeed_delay =
		interactive_info[2] == 0 ? 0 : (u32)interactive_info[2];

	return 0;
}

static int build_clk_table(void)
{
	int dt_rows = dt_info.gpu_dvfs_table_size.row;
	int array_size = dt_rows * dt_info.gpu_dvfs_table_size.col;
	struct _dt_clock_item *dt_table;
	u32 *raw_table;
	unsigned long cal_rates[G3D_MAX_CAL_LV];
	int cal_lv_num = 0, valid_cnt = 0, out_row = 0;
	u32 cal_max = 0;
	int row = 0, i = 0;

	if (array_size <= 0) {
		/* TODO: print error message */
		return -EINVAL;
	}

	raw_table = kcalloc(array_size, sizeof(*raw_table), GFP_KERNEL);
	if (!raw_table)
		return -ENOMEM;

	gpexbe_devicetree_read_u32_array("gpu_dvfs_table", raw_table, array_size);

	dt_table = kcalloc(dt_rows, sizeof(*dt_table), GFP_KERNEL);
	if (!dt_table) {
		kfree(raw_table);
		return -ENOMEM;
	}

	for (row = 0; row < dt_rows; row++) {
		int table_idx = row * dt_info.gpu_dvfs_table_size.col;

		dt_table[row].clock = raw_table[table_idx];
		dt_table[row].min_threshold = raw_table[table_idx + 1];
		dt_table[row].max_threshold = raw_table[table_idx + 2];
		dt_table[row].down_staycount = raw_table[table_idx + 3];
		dt_table[row].mem_freq = raw_table[table_idx + 4];
		dt_table[row].cpu_little_min_freq = raw_table[table_idx + 5];

		if (dt_info.gpu_pmqos_cpu_cluster_num == 3) {
			dt_table[row].cpu_middle_min_freq = raw_table[table_idx + 6];
			/* Do not throttle Big CPU cores during heavy GPU load */
			dt_table[row].cpu_big_max_freq = CPU_MAX;
		} else {
			/* Assuming cpu cluster number is 2 */
			dt_table[row].cpu_big_max_freq = CPU_MAX;
		}

#if IS_ENABLED(CONFIG_SOC_EXYNOS2100)
		dt_table[row].llc_ways = raw_table[table_idx + 8];
#endif
	}

	kfree(raw_table);

	/*
	 * Rebuild GPU DVFS table dynamically from live CAL-IF G3D rates so
	 * overclocked SRAM FVMAP levels work purely from kernel Image without
	 * requiring DTB modifications.
	 */
	if (dt_info.g3d_cmu_cal_id) {
		cal_lv_num = cal_dfs_get_lv_num(dt_info.g3d_cmu_cal_id);
		cal_max = (u32)cal_dfs_get_max_freq(dt_info.g3d_cmu_cal_id);
		if (cal_lv_num > 0 && cal_lv_num <= G3D_MAX_CAL_LV &&
		    cal_dfs_get_rate_table(dt_info.g3d_cmu_cal_id, cal_rates) == cal_lv_num) {
			for (i = 0; i < cal_lv_num; i++) {
				u32 freq = (u32)cal_rates[i];

				if (freq <= cal_max && freq >= dt_info.gpu_min_clock)
					valid_cnt++;
			}
		}
	}

	if (valid_cnt > 0) {
		clock_table = kcalloc(valid_cnt, sizeof(*clock_table), GFP_KERNEL);
		if (!clock_table) {
			clock_table = dt_table;
			return 0;
		}

		for (i = 0; i < cal_lv_num && out_row < valid_cnt; i++) {
			u32 freq = (u32)cal_rates[i];
			bool matched = false;

			if (freq > cal_max || freq < dt_info.gpu_min_clock)
				continue;

			for (row = 0; row < dt_rows; row++) {
				if (dt_table[row].clock == freq) {
					clock_table[out_row] = dt_table[row];
					matched = true;
					break;
				}
			}

			if (!matched) {
				/* Inherit top-tier QoS policy from DT for new OC levels */
				clock_table[out_row] = dt_table[0];
				clock_table[out_row].clock = freq;
				clock_table[out_row].min_threshold = 78;
				clock_table[out_row].max_threshold = (out_row == 0) ? 100 : 98;
				clock_table[out_row].down_staycount = (out_row == 0) ? 9 : 5;
				clock_table[out_row].cpu_big_max_freq = CPU_MAX;
			} else if (out_row > 0 && clock_table[out_row].max_threshold >= 100) {
				/* Former DT top clock is no longer the highest level */
				clock_table[out_row].max_threshold = 95;
				clock_table[out_row].down_staycount = 5;
			}

			GPU_LOG(MALI_EXYNOS_INFO,
				"clk [%d] up [%d] down [%d] staycnt [%d] mif [%d] lit [%d] mid [%d] big [%d]\n",
				clock_table[out_row].clock,
				clock_table[out_row].max_threshold,
				clock_table[out_row].min_threshold,
				clock_table[out_row].down_staycount,
				clock_table[out_row].mem_freq,
				clock_table[out_row].cpu_little_min_freq,
				clock_table[out_row].cpu_middle_min_freq,
				clock_table[out_row].cpu_big_max_freq);

			out_row++;
		}

		if (out_row > 0) {
			clock_table[0].max_threshold = 100;
			clock_table[out_row - 1].min_threshold = 0;
			dt_info.gpu_dvfs_table_size.row = out_row;
			dt_info.gpu_max_clock = clock_table[0].clock;
			kfree(dt_table);
			return 0;
		}

		kfree(clock_table);
	}

	clock_table = dt_table;

	return 0;
}

static int build_cl_pmqos_table(void)
{
	int dt_rows = dt_info.gpu_cl_pmqos_table_size.row;
	int array_size = dt_rows * dt_info.gpu_cl_pmqos_table_size.col;
	int num_rows = dt_info.gpu_dvfs_table_size.row;
	struct _dt_clqos_item *dt_clqos;
	u32 *raw_table;
	int row = 0, j = 0;

	if (array_size <= 0) {
		clqos_table = kcalloc(num_rows, sizeof(*clqos_table), GFP_KERNEL);
		if (!clqos_table)
			return -ENOMEM;

		for (row = 0; row < num_rows; row++) {
			clqos_table[row].clock = clock_table[row].clock;
			clqos_table[row].big_max = CPU_MAX;
		}

		dt_info.gpu_cl_pmqos_table_size.row = num_rows;
		dt_info.gpu_cl_pmqos_table_size.col = 1;

		return 0;
	}

	raw_table = kcalloc(array_size, sizeof(*raw_table), GFP_KERNEL);
	if (!raw_table)
		return -ENOMEM;

	gpexbe_devicetree_read_u32_array("gpu_cl_pmqos_table", raw_table, array_size);

	dt_clqos = kcalloc(dt_rows, sizeof(*dt_clqos), GFP_KERNEL);
	if (!dt_clqos) {
		kfree(raw_table);
		return -ENOMEM;
	}

	for (row = 0; row < dt_rows; row++) {
		int table_idx = row * dt_info.gpu_cl_pmqos_table_size.col;

		dt_clqos[row].clock = raw_table[table_idx];
		dt_clqos[row].mif_min = raw_table[table_idx + 1];
		dt_clqos[row].little_min = raw_table[table_idx + 2];
		dt_clqos[row].middle_min = raw_table[table_idx + 3];
		dt_clqos[row].big_max = CPU_MAX;
	}

	kfree(raw_table);

	clqos_table = kcalloc(num_rows, sizeof(*clqos_table), GFP_KERNEL);
	if (!clqos_table) {
		clqos_table = dt_clqos;
		return 0;
	}

	for (row = 0; row < num_rows; row++) {
		bool matched = false;

		for (j = 0; j < dt_rows; j++) {
			if (dt_clqos[j].clock == clock_table[row].clock) {
				clqos_table[row] = dt_clqos[j];
				matched = true;
				break;
			}
		}

		if (!matched) {
			clqos_table[row] = dt_clqos[0];
			clqos_table[row].clock = clock_table[row].clock;
			clqos_table[row].big_max = CPU_MAX;
		}
	}

	dt_info.gpu_cl_pmqos_table_size.row = num_rows;
	kfree(dt_clqos);

	return 0;
}

static void read_from_dt(void)
{
	/* clock backend */
	gpexbe_devicetree_read_u32("g3d_cmu_cal_id", &dt_info.g3d_cmu_cal_id);

	/* PM backend */
	gpexbe_devicetree_read_string("g3d_genpd_name", &dt_info.g3d_genpd_name);

	/* CLOCK */
	gpexbe_devicetree_read_u32("gpu_max_clock", &dt_info.gpu_max_clock);
	gpexbe_devicetree_read_u32("gpu_min_clock", &dt_info.gpu_min_clock);
	gpexbe_devicetree_read_u32("gpu_pmqos_cpu_cluster_num", &dt_info.gpu_pmqos_cpu_cluster_num);

	gpexbe_devicetree_read_u32_array("gpu_dvfs_table_size", (int *)&dt_info.gpu_dvfs_table_size,
					 2);
	gpexbe_devicetree_read_u32_array("gpu_cl_pmqos_table_size",
					 (int *)&dt_info.gpu_cl_pmqos_table_size, 2);

	/* DEBUG_BACKEND */
	gpexbe_devicetree_read_u32("gpu_ess_id_type", &dt_info.gpu_ess_id_type);

	/* LEGACY DVFS */
	gpexbe_devicetree_read_string("governor", &dt_info.governor);
	gpexbe_devicetree_read_u32("gpu_dvfs_bl_config_clock", &dt_info.gpu_dvfs_bl_config_clock);
	gpexbe_devicetree_read_u32("gpu_dvfs_polling_time", &dt_info.gpu_dvfs_polling_time);

	/* IFPO */
	gpexbe_devicetree_read_u32("gpu_inter_frame_pm", &dt_info.gpu_inter_frame_pm);

	/* PM BACKEND */
	gpexbe_devicetree_read_u32("gpu_pmu_status_reg_offset", &dt_info.gpu_pmu_status_reg_offset);
	gpexbe_devicetree_read_u32("gpu_pmu_status_local_pwr_mask",
				   &dt_info.gpu_pmu_status_local_pwr_mask);

	/* PM */
	gpexbe_devicetree_read_u32("gpu_runtime_pm_delay_time", &dt_info.gpu_runtime_pm_delay_time);

	/* QOS */
	gpexbe_devicetree_read_u32("gpu_bts_support", &dt_info.gpu_bts_support);
	gpexbe_devicetree_read_u32("gpu_mo_min_clock", &dt_info.gpu_mo_min_clock);

	/* UTILS */
	gpexbe_devicetree_read_u32("gpu_debug_level", &dt_info.gpu_debug_level);

	/* HCM */
	gpexbe_devicetree_read_u32("gpu_heavy_compute_cpu0_min_clock;",
				   &dt_info.gpu_heavy_compute_cpu0_min_clock);
	gpexbe_devicetree_read_u32("gpu_heavy_compute_vk_cpu0_min_clock;",
				   &dt_info.gpu_heavy_compute_vk_cpu0_min_clock);

	/* TSG */
	gpexbe_devicetree_read_u32("gpu_weight_table_idx_0", &dt_info.gpu_weight_table_idx_0);
	gpexbe_devicetree_read_u32("gpu_weight_table_idx_1", &dt_info.gpu_weight_table_idx_1);
}

/******************
 * GETTERS
 * ***************/
dt_clock_item *gpexbe_devicetree_get_clock_table(void)
{
	return clock_table;
}

/********************************************
 * Helper Functions. (Must remain non static)
 * ******************************************/
int gpexbe_devicetree_get_int_internal(size_t offset, const char *str)
{
	//pr_warn("mali: %s %s %d\n", __func__, str, *(int*)((u8*)&dt_info + offset));
	//GPU_LOG(MALI_EXYNOS_INFO, "%s: %s\n", of_string, *of_data);
	return *(int *)((u8 *)&dt_info + offset);
}

char *gpexbe_devicetree_get_str_internal(size_t offset, const char *str)
{
	//pr_warn("mali: %s %s %s\n", __func__, str, *(char**)((u8*)&dt_info + offset));
	//GPU_LOG(MALI_EXYNOS_INFO, "%s: %s\n", of_string, *of_data);
	return *(char **)((u8 *)&dt_info + offset);
}

gpu_dt *gpexbe_devicetree_get_gpu_dt(void)
{
	return &dt_info;
}

/************************************************************************
 * INIT and TERM functions
 ************************************************************************/

int gpexbe_devicetree_init(struct device *dev)
{
	dt_info.dev = dev;
	read_from_dt();
	build_clk_table();
	build_cl_pmqos_table();
	read_interactive_info_array();

	dt_info.gpu_dvfs_table = clock_table;
	dt_info.gpu_cl_pmqos_table = clqos_table;

	dt_info.initialized = 1;

	return 0;
}

void gpexbe_devicetree_term(void)
{
	kfree(clock_table);
	kfree(clqos_table);

	clock_table = NULL;
	clqos_table = NULL;

	memset(&dt_info, 0, sizeof(gpu_dt));

	return;
}
