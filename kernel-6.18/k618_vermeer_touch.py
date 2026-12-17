import sys
from pathlib import Path


def replace(file, old, new):
    data = file.read_text()
    if data.count(old) != 1:
        raise SystemExit(f"{file}: expected one occurrence of {old!r}")
    file.write_text(data.replace(old, new))


goodix = Path(sys.argv[1])
xiaomi = Path(sys.argv[2])
core = goodix / "goodix_ts_core.c"
update = goodix / "goodix_brl_fwupdate.c"

# Vermeer's TouchFeature HAL uses 520-byte frames for reads and ioctls.
common = xiaomi / "xiaomi_touch_type_common.h"
replace(common, "#define CMD_DATA_BUF_SIZE\t256", "#define CMD_DATA_BUF_SIZE\t128")
replace(common, "} common_data_t;", """} common_data_t;
_Static_assert(sizeof(common_data_t) == 520, "Vermeer TouchFeature frame size");""")
replace(xiaomi / "xiaomi_touch_core.c",
        "\tif (!xiaomi_touch_data)\n\t\treturn;\n\n\tLOG_DEBUG(\"add touch id",
        "\tif (!xiaomi_touch_data || length < 0 || length > ARRAY_SIZE(common_data->data_buf))\n"
        "\t\treturn;\n\n\tLOG_DEBUG(\"add touch id")

# Match the K70's own DT directly so that the Berlin D IC type and cfg are preserved.
replace(goodix / "goodix_brl_spi.c", '"goodix,gt9615"', '"xiaomi,vermeer-spi"')
replace(core, '"goodix,support-super-resolution"', '"goodix,super-resolution-factor"')
replace(goodix / "goodix_ts_core.h", "#define TOUCH_ID\t\t\t1", "#define TOUCH_ID\t\t\t0")
replace(core, "PANEL_EVENT_NOTIFICATION_SECONDARY,", "PANEL_EVENT_NOTIFICATION_PRIMARY,")
replace(core, "PANEL_EVENT_NOTIFIER_CLIENT_SECONDARY_TOUCH", "PANEL_EVENT_NOTIFIER_CLIENT_PRIMARY_TOUCH")
replace(core, '"popsicle_goodix_thp_config.ini"', '"goodix_cfg_group_vermeer"')

# Port f870785 to the source-built stack: without THP userspace, mode 3
# needs the controller FOD notification too. Keep the suspend duplicate guard.
replace(core,
        "if (((driver_get_touch_mode(TOUCH_ID, DATA_MODE_10) == 3) && (goodix_core_data->super_wallpaper == 0))\n"
        "\t\t\t|| goodix_core_data->fod_down_before_suspend)",
        "if (goodix_core_data->fod_down_before_suspend)")
device = xiaomi / "xiaomi_touch_device.c"
replace(device,
        'snprintf(name[touch_id], DEVICE_NAME_LEN_MAX, "Xiaomi_Touch_Input_%d", touch_id);',
        'snprintf(name[touch_id], DEVICE_NAME_LEN_MAX, "goodix_ts");')
# goodix_ts_report_finger emits these axes for FOD; evdev drops undeclared axes.
replace(device,
        "\tinput_set_abs_params(input_dev, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);",
        "\tinput_set_abs_params(input_dev, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);\n"
        "\tinput_set_abs_params(input_dev, ABS_MT_WIDTH_MAJOR, 0, 255, 0, 0);\n"
        "\tinput_set_abs_params(input_dev, ABS_MT_WIDTH_MINOR, 0, 255, 0, 0);")

# Match the 6.18 namespace and sysfs callback declarations.
namespace = "VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver"
replace(core, f"MODULE_IMPORT_NS({namespace});", f'MODULE_IMPORT_NS("{namespace}");')
replace(update, "struct bin_attribute *attr,", "const struct bin_attribute *attr,")

# Keep the controller firmware installed by the ROM. Load its normal config separately.
replace(core, "\tint update_flag = UPDATE_MODE_BLOCK | UPDATE_MODE_SRC_REQUEST;\n", "")
replace(core, """\t\tts_err("failed to get version info, try to upgrade");
\t\tupdate_flag |= UPDATE_MODE_FORCE;
\t\tgoto upgrade;""", """\t\tts_err("failed to get version info");
\t\tgoto err_out;""")
replace(core, "\nupgrade:\n", "\n")
replace(core, """\tts_info("update flag: 0x%X", update_flag);
\tret = goodix_do_fw_update(cd->ic_configs[CONFIG_TYPE_NORMAL],update_flag);
\tif (ret) {
\t\tts_err("failed do fw update");
\t}
""", "")
replace(update, "\tif (!fwu_ctrl->initialized) {",
        "\t/* This port uses the firmware already installed on the IC. */\n"
        "\tif (IS_ENABLED(CONFIG_K618_VERMEER_KEEP_TOUCH_FW))\n\t\treturn -EOPNOTSUPP;\n\n"
        "\tif (!fwu_ctrl->initialized) {")

hardware = goodix / "goodix_brl_hw.c"
replace(goodix / "goodix_ts_core.h", "\tsize_t irq_trig_cnt;", """\tsize_t irq_trig_cnt;
\tatomic64_t stale_frames;
\tatomic64_t bad_heads;
\tatomic64_t stale_flood_windows;
\tu64 stale_start_ns;
\tu64 stale_last_ns;
\tu32 stale_count;
\tu64 idle_attempt_ns;
\tatomic64_t idle_attempts;
\tatomic64_t empty_heads;
\tatomic64_t idle_errors;""")
replace(core, '"trigger-count:%zu\\n",\n\t\tcore_data->irq_trig_cnt);',
        r'''"trigger-count:%zu\nstale-frames:%lld\n"
		"bad-heads:%lld\nstale-flood-windows:%lld\n"
		"empty-heads:%lld\nidle-attempts:%lld\nidle-errors:%lld\n",
		core_data->irq_trig_cnt, atomic64_read(&core_data->stale_frames),
		atomic64_read(&core_data->bad_heads),
		atomic64_read(&core_data->stale_flood_windows),
		atomic64_read(&core_data->empty_heads),
		atomic64_read(&core_data->idle_attempts),
		atomic64_read(&core_data->idle_errors));''')

irq_handler = "static irqreturn_t goodix_ts_threadirq_func(int irq, void *data)"
replace(core, irq_handler, """static bool stale_idle = true;
module_param(stale_idle, bool, 0644);
MODULE_PARM_DESC(stale_idle, "Enter Goodix idle after sustained stale coordinate frames");

static void vermeer_try_idle(struct goodix_ts_core *cd)
{
	int idle[3] = { 1, 0, 0 };
	int scan[3] = { 0, 462, 100 };
	u64 now = cd->stale_last_ns;
	int ret;

	if (!READ_ONCE(stale_idle) || cd->stale_count < 80 ||
	    now - cd->stale_start_ns < 500 * NSEC_PER_MSEC ||
	    (cd->idle_attempt_ns && now - cd->idle_attempt_ns < 3 * NSEC_PER_SEC))
		return;

	if (!mutex_trylock(&cd->core_mutex))
		return;
	if (cd->work_status == TP_NORMAL && !atomic_read(&cd->suspended) &&
	    !cd->tp_pm_suspend && !cd->enable_touch_raw && !cd->fod_finger &&
	    !cd->fod_display_enabled && !cd->board_data.pen_enable &&
	    !cd->ts_event.touch_data.touch_num && cd->input_dev &&
	    !test_bit(BTN_TOUCH, cd->input_dev->key) &&
	    driver_get_touch_mode(TOUCH_ID, DATA_MODE_0) == 0) {
		cd->idle_attempt_ns = now;
		atomic64_inc(&cd->idle_attempts);
		ret = goodix_htc_enter_idle(scan);
		if (!ret)
			ret = goodix_htc_enter_idle(idle);
		if (ret)
			atomic64_inc(&cd->idle_errors);
	}
	mutex_unlock(&cd->core_mutex);
}

""" + irq_handler)
replace(core, "\tret = hw_ops->event_handler(core_data, ts_event);",
        "\tret = hw_ops->event_handler(core_data, ts_event);\n"
        "\tif (ret == -ENODATA && core_data->stale_count)\n"
        "\t\tvermeer_try_idle(core_data);")

event_handler = "static int brl_event_handler(struct goodix_ts_core *cd,"
replace(hardware, "\tif (event_status == 0) {\n\t\tts_event->event_type = EVENT_INVALID;",
        "\tif (event_status == 0) {\n\t\tatomic64_inc(&cd->empty_heads);\n"
        "\t\tts_event->event_type = EVENT_INVALID;")
replace(hardware, event_handler, """static bool vermeer_stale_head(const u8 *head)
{
	return !head[0] && !head[2] && !head[3] && !head[4] && !head[5] &&
	       (head[6] | (head[7] << 8)) == head[1] + 0x80;
}

static void vermeer_count_stale(struct goodix_ts_core *cd)
{
	u64 now = ktime_get_boottime_ns();

	atomic64_inc(&cd->stale_frames);
	if (!cd->stale_count || now - cd->stale_last_ns >= 100 * NSEC_PER_MSEC ||
	    now - cd->stale_start_ns >= NSEC_PER_SEC) {
		cd->stale_start_ns = now;
		cd->stale_count = 0;
	}
	cd->stale_last_ns = now;
	if (++cd->stale_count == 151)
		atomic64_inc(&cd->stale_flood_windows);
}

""" + event_handler)
replace(hardware, "\t\tif (tp_frame == NULL)",
        "\t\tcd->stale_count = 0;\n\t\tif (tp_frame == NULL)")
replace(hardware, '\t\tts_err("failed get event head data");',
        '\t\tcd->stale_count = 0;\n\t\tts_err("failed get event head data");')
replace(hardware, '''	if (checksum_cmp(pre_buf, IRQ_EVENT_HEAD_LEN, CHECKSUM_MODE_U8_LE)) {
		ts_err("touch head checksum err");
		ts_err("touch_head %*ph", IRQ_EVENT_HEAD_LEN, pre_buf);''',
        r'''	if (vermeer_stale_head(pre_buf)) {
		vermeer_count_stale(cd);
		return -ENODATA;
	}
	cd->stale_count = 0;
	if (checksum_cmp(pre_buf, IRQ_EVENT_HEAD_LEN, CHECKSUM_MODE_U8_LE)) {
		atomic64_inc(&cd->bad_heads);
		pr_err_ratelimited("goodix: touch head checksum err %*ph\n",
				   IRQ_EVENT_HEAD_LEN, pre_buf);''')

# Restore coordinate reporting after setup and after either resume path leaves doze.
replace(core, "\tgoodix_core_data->sync_mode = DIFF_AUTO_SYNC;  //AUTO_SYNC\n", "")
replace(core, "\tgoodix_core_data->enable_touch_raw = 1;\n", "")
replace(core, "\t/* init other resources */",
        "\tcd->sync_mode = DIFF_AUTO_SYNC;\n"
        "\tret = goodix_htc_enable(0);\n"
        "\tif (ret)\n\t\tts_err(\"failed to restore normal mode at probe: %d\", ret);\n\n"
        "\t/* init other resources */")
replace(core, "\t/* enable irq */\n\thw_ops->irq_enable(core_data, true);",
        "\tret = goodix_htc_enable(0);\n"
        "\tif (ret)\n\t\tts_err(\"failed to restore normal mode on resume: %d\", ret);\n"
        "\t/* enable irq */\n\thw_ops->irq_enable(core_data, true);")
