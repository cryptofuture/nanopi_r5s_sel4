// SPDX-License-Identifier: GPL-2.0
#include <i2c.h>
#include <linux/delay.h>

static int r5s_cpu_uv(void)
{
    ofnode node = ofnode_path("/i2c@fdd40000/regulator@1c");
    struct udevice *bus, *chip;
    u8 id, sel, confirm;

    if (!ofnode_valid(node) || !ofnode_device_is_compatible(node, "tcs,tcs4525") ||
        ofnode_read_u32_default(node, "fcs,suspend-voltage-selector", 0) != 1 ||
        ofnode_read_u32_default(node, "reg", 0) != 0x1c ||
        uclass_get_device_by_ofnode(UCLASS_I2C, ofnode_get_parent(node), &bus) ||
        i2c_get_chip(bus, 0x1c, 1, &chip) ||
        dm_i2c_read(chip, 3, &id, 1) || (id & 15) != 12 ||
        dm_i2c_read(chip, 0x11, &sel, 1) || !(sel & BIT(7)))
        return 0;
    udelay(1000);
    if (dm_i2c_read(chip, 0x11, &confirm, 1) || sel != confirm)
        return 0;
    return 600000 + (sel & 127) * 6250;
}

static bool r5s_thermal_ready(struct rk3568_cru *cru)
{
    void *tsadc = (void *)0xfe710000UL;
    u32 code, trip;

    /* Do not touch an unclocked TSADC. The board routes active-low TSHUT to GPIO0_A1. */
    if ((readl(&cru->clkgate_con[26]) & 0x70) ||
        (readl(&cru->softrst_con[24]) & 6) || (readl(&cru->softrst_con[29]) & BIT(7)) ||
        (readl((void *)0xfdc20000UL) & 0xf0) != 0x20)
        return false;
    if ((readl(tsadc + 4) & 0x111) != 0x11 || !(readl(tsadc + 8) & BIT(4)))
        return false;
    code = readl(tsadc + 0x20) & 0xfff;
    trip = readl(tsadc + 0x40) & 0xfff;
    /* RK3568 CPU channel, 0 to 70 C at entry and shutdown at 85 to 95 C. */
    return code >= 1856 && code <= 2332 && trip >= 2436 && trip <= 2500;
}

static bool r5s_armclk_at(struct rk3568_cru *cru, unsigned int mhz)
{
    u32 c0 = readl(&cru->pll[APLL].con0);
    u32 c1 = readl(&cru->pll[APLL].con1);
    unsigned int div = ((c0 >> 12) & 7) * (c1 & 63) * ((c1 >> 6) & 7);

    return (readl(&cru->mode_con00) & 3) == 1 && (c1 & 0x3400) == 0x1400 &&
           !(readl(&cru->clksel_con[0]) & 0x9f5f) &&
           !(readl(&cru->clksel_con[1]) & 0x1f1f) &&
           div && 24 * (c0 & 0xfff) == mhz * div;
}

#if R5S_ARMCLK_MHZ == 1992
#include <dm/root.h>
#include <misc.h>
#define R5S_MIN_CPU_UV 1150000
static struct clk r5s_cpu;

static bool r5s_max_supported(void)
{
    struct udevice *otp;
    u8 model[2], spec, remark;

    if (uclass_get_device_by_driver(UCLASS_MISC, DM_DRIVER_GET(rockchip_otp), &otp) ||
        misc_read(otp, 0x02, model, 2) != 2 || model[0] != 0x35 || model[1] != 0x68 ||
        misc_read(otp, 0x56, &remark, 1) != 1 || misc_read(otp, 0x07, &spec, 1) != 1)
        return false;
    /* FriendlyARM uses the five-bit remark in preference to the original grade. */
    spec = (remark & 31) ? (remark & 31) : (spec & 31);
    return spec <= 2 || spec == 0x13;
}

static bool r5s_set_checked(struct rk3568_clk_priv *priv, unsigned int mhz)
{
    unsigned long hz = mhz * 1000000UL;
    struct rk3568_cru *cru = priv->cru;

    if (clk_set_rate(&r5s_cpu, hz) != hz || clk_get_rate(&r5s_cpu) != hz)
        return false;
    /* PVTPLL has no CRU rate readback. Only firmware knows its programmed rate. */
    if (readl(&cru->clksel_con[0]) & BIT(15))
        return !((readl(&cru->clksel_con[0]) | readl(&cru->clksel_con[1])) & 0x1f1f);
    return r5s_armclk_at(cru, mhz);
}
#elif R5S_ARMCLK_MHZ == 1104
#define R5S_MIN_CPU_UV 900000
bool r5s_armclk_transition;

static bool r5s_set_checked(struct rk3568_clk_priv *priv, unsigned int mhz)
{
    int ret;

    r5s_armclk_transition = true;
    ret = rk3568_armclk_set_clk(priv, mhz * 1000000UL);
    r5s_armclk_transition = false;
    return !ret && r5s_armclk_at(priv->cru, mhz);
}
#else
#error Unsupported R5S ARMCLK trial
#endif

int r5s_armclk_trial(void);
int r5s_armclk_trial(void)
{
    struct udevice *dev;
    struct rk3568_clk_priv *priv;
    int uv;
    bool thermal;

    if (uclass_get_device_by_driver(UCLASS_CLK, DM_DRIVER_GET(rockchip_rk3568_cru), &dev)) {
        puts("R5S ARMCLK unchanged: CRU unavailable\n");
        return 0;
    }
    priv = dev_get_priv(dev);
    if (!r5s_armclk_at(priv->cru, 816)) {
        puts("R5S ARMCLK unchanged: expected 816 MHz from APLL\n");
        return 0;
    }
    uv = r5s_cpu_uv();
    thermal = r5s_thermal_ready(priv->cru);
    printf("R5S ARMCLK initial=816 MHz target=%d MHz selector_uv=%d thermal_ready=%d\n",
           R5S_ARMCLK_MHZ, uv, thermal);
    if (uv < R5S_MIN_CPU_UV || uv > 1150000) {
        puts("R5S ARMCLK unchanged: supply check failed\n");
        return 0;
    }
    if (!thermal) {
        puts("R5S ARMCLK unchanged: thermal check failed\n");
        return 0;
    }
#if R5S_ARMCLK_MHZ == 1992
    ofnode scmi = ofnode_path("/firmware/scmi");

    if (!r5s_max_supported()) {
        puts("R5S ARMCLK unchanged: unsupported or unreadable CPU grade\n");
        return 0;
    }
    if (!ofnode_valid(scmi) || !ofnode_device_is_compatible(scmi, "arm,scmi-smc") ||
        ofnode_read_u32_default(scmi, "arm,smc-id", 0) != 0x82000010 ||
        device_bind(dm_root(), DM_DRIVER_GET(scmi_smccc), "scmi", NULL, scmi, NULL) ||
        clk_get_by_index_nodev(ofnode_path("/cpus/cpu@0"), 0, &r5s_cpu) ||
        r5s_cpu.id || !ofnode_equal(dev_ofnode(r5s_cpu.dev), ofnode_path("/firmware/scmi/protocol@14")) ||
        clk_get_rate(&r5s_cpu) != 816000000) {
        puts("R5S ARMCLK unchanged: SCMI clock check failed\n");
        return 0;
    }
#endif
    if (!r5s_set_checked(priv, R5S_ARMCLK_MHZ) || !r5s_thermal_ready(priv->cru) ||
        r5s_cpu_uv() != uv) {
        if (!r5s_set_checked(priv, 816)) {
            puts("R5S ARMCLK rollback unverified: stopping handoff\n");
            return -EIO;
        }
        puts("R5S ARMCLK restored to 816 MHz\n");
        return 0;
    }
    printf("R5S ARMCLK readback %d MHz\n", R5S_ARMCLK_MHZ);
    return 0;
}
