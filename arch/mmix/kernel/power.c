// SPDX-License-Identifier: GPL-2.0-only
#include <linux/io.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>

#define VIRT_CTRL_FEATURES	0x00
#define VIRT_CTRL_COMMAND	0x04
#define VIRT_CTRL_POWER		BIT(0)
#define VIRT_CTRL_RESET		1
#define VIRT_CTRL_HALT		2

static int mmix_virt_power_off(struct sys_off_data *data)
{
	void __iomem *base = data->cb_data;

	iowrite32be(VIRT_CTRL_HALT, base + VIRT_CTRL_COMMAND);
	return NOTIFY_DONE;
}

static int mmix_virt_restart(struct sys_off_data *data)
{
	void __iomem *base = data->cb_data;

	iowrite32be(VIRT_CTRL_RESET, base + VIRT_CTRL_COMMAND);
	return NOTIFY_DONE;
}

static int mmix_virt_power_probe(struct platform_device *pdev)
{
	void __iomem *base;
	int error;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);
	if (!(ioread32be(base + VIRT_CTRL_FEATURES) & VIRT_CTRL_POWER))
		return -ENODEV;

	error = devm_register_sys_off_handler(&pdev->dev, SYS_OFF_MODE_POWER_OFF,
					  SYS_OFF_PRIO_DEFAULT,
					  mmix_virt_power_off, base);
	if (error)
		return dev_err_probe(&pdev->dev, error, "cannot register power-off handler\n");

	return devm_register_sys_off_handler(&pdev->dev, SYS_OFF_MODE_RESTART,
					     SYS_OFF_PRIO_DEFAULT,
					     mmix_virt_restart, base);
}

static const struct of_device_id mmix_virt_power_match[] = {
	{ .compatible = "qemu,mmix-virt-syscon" },
	{ }
};

static struct platform_driver mmix_virt_power_driver = {
	.probe = mmix_virt_power_probe,
	.driver = {
		.name = "mmix-virt-power",
		.of_match_table = mmix_virt_power_match,
	},
};
builtin_platform_driver(mmix_virt_power_driver);
