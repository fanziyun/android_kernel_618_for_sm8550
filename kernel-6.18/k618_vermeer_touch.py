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
