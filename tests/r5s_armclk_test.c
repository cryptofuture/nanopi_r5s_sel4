#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef int ofnode;
struct udevice { int unused; };
struct rk3568_cru {
    struct { u32 con0, con1; } pll[1];
    u32 mode_con00, clksel_con[2], clkgate_con[36], softrst_con[30];
};
struct rk3568_clk_priv { struct rk3568_cru *cru; };
static struct rk3568_cru cru;
static struct rk3568_clk_priv mock_priv = { &cru };
static struct udevice device;
static int uv_sel, temp, trip, calls, fault, id, route, control;
#define BIT(n) (1U << (n))
#define APLL 0
#define ofnode_path(p) 1
#define ofnode_valid(n) (n)
#define ofnode_device_is_compatible(n,s) true
#define ofnode_read_u32_default(n,p,d) ((p)[0]=='f' ? 1 : (p)[0]=='a' ? 0x82000010 : 0x1c)
#define device_bind(root,drv,name,plat,node,dev) (fault==15)
#define uclass_get_device_by_ofnode(c,n,d) (*(d)=&device, 0)
#define uclass_get_device_by_driver(c,n,d) (*(d)=&device, 0)
#define dev_get_priv(d) ((void)(d), &mock_priv)
#define i2c_get_chip(b,a,l,d) (*(d)=(b), 0)
#define udelay(t) ((void)0)
static int dm_i2c_read(struct udevice *dev, int reg, u8 *v, int n) {
    assert(dev==&device && n==1 && (reg==3 || reg==0x11));
    *v = reg==3 ? id : uv_sel;
    if (fault==1) uv_sel++;
    return fault==2;
}
static u32 readl(void *ptr) {
    switch ((uintptr_t)ptr) {
    case 0xfdc20000: return route;
    case 0xfe710004: return control;
    case 0xfe710008: return 16;
    case 0xfe710020: return temp;
    case 0xfe710040: return trip;
    default: return *(u32 *)ptr;
    }
}
static int program_rate(unsigned long hz) {
    assert(hz==(calls ? 816000000 : R5S_ARMCLK_MHZ*1000000UL));
    calls++;
    if (fault==3 || (fault==4 && calls==1)) return -1;
    cru.pll[0].con0=0x1000 | (hz/24000000);
    if (fault==5) temp=2400;
    if (fault==6 && calls==1) uv_sel--;
    return 0;
}
#if R5S_ARMCLK_MHZ == 1992
static u8 model, spec, remark;
static int misc_read(struct udevice *dev, int offset, u8 *bytes, int n) {
    assert(dev==&device);
    switch (offset) {
    case 2: assert(n==2); bytes[0]=0x35; bytes[1]=model; break;
    case 7: assert(n==1); *bytes=spec; break;
    case 0x56: assert(n==1); *bytes=remark; break;
    default: assert(0);
    }
    return fault==16 ? -EIO : n;
}
struct clk { struct udevice *dev; int id; };
#define dev_ofnode(d) ((d)==&device)
#define ofnode_equal(a,b) ((a)==(b))
static unsigned long reported;
static int clk_get_by_index_nodev(ofnode n, int i, struct clk *c) {
    assert(n==1 && i==0);
    *c=(struct clk){&device, fault==8};
    reported=fault==9 ? 600000000 : 816000000;
    return fault==7;
}
static unsigned long clk_get_rate(struct clk *c) {
    assert(c->dev==&device && !c->id);
    return fault==10 && calls==1 ? 1800000000 : reported;
}
static unsigned long clk_set_rate(struct clk *c, unsigned long hz) {
    assert(c->dev==&device && !c->id);
    if (program_rate(hz)) return (unsigned long)-EIO;
    if (fault==11 && calls==1) cru.pll[0].con0--;
    if (fault==12 || fault==13) cru.clksel_con[0]=BIT(15) | (fault==13 && calls==1);
    reported=hz;
    return fault==14 && calls==1 ? 1800000000 : hz;
}
#else
static int rk3568_armclk_set_clk(struct rk3568_clk_priv *p, unsigned long hz) {
    assert(p==&mock_priv);
    return program_rate(hz);
}
#endif
#include "../firmware/r5s_armclk.h"

static void reset(void) {
#if R5S_ARMCLK_MHZ == 1992
    model=0x68; spec=0x42; remark=0;
#endif
    cru=(struct rk3568_cru){.mode_con00=1, .pll={{0x2044,0x1441}}};
    uv_sel=128+(R5S_ARMCLK_MHZ==1992 ? 88 : 48);
    temp=2024; trip=2500; id=12; calls=fault=0; route=0x20; control=0x11;
}
#define SKIP(change) do { reset(); change; assert(!r5s_armclk_trial() && !calls); } while (0)
int main(void) {
    SKIP(uv_sel--); SKIP(uv_sel=128+89); SKIP(uv_sel=48); SKIP(id=0);
    SKIP(fault=1); SKIP(fault=2); SKIP(trip++); SKIP(temp=2333);
    SKIP(temp=0); SKIP(route=0); SKIP(control=0); SKIP(control|=256);
    SKIP(cru.clkgate_con[26]=16); SKIP(cru.softrst_con[29]=128);
    SKIP(cru.clksel_con[1]=1); SKIP(cru.clksel_con[0]=64);
    SKIP(cru.pll[0].con1^=1024); SKIP(cru.mode_con00=0);
    reset(); assert(!r5s_armclk_trial() && calls==1 && r5s_armclk_at(&cru,R5S_ARMCLK_MHZ));
    reset(); fault=6; assert(!r5s_armclk_trial() && calls==2 && r5s_armclk_at(&cru,816));
#if R5S_ARMCLK_MHZ == 1992
    SKIP(fault=7); SKIP(fault=8); SKIP(fault=9); SKIP(fault=15);
    SKIP(fault=16); SKIP(model=0x66); SKIP(spec=0xa); SKIP(spec=0xd);
    SKIP(remark=0x2a); SKIP(remark=0x1f);
    reset(); spec=0xa; remark=0x13; assert(r5s_max_supported());
    reset(); fault=10; assert(!r5s_armclk_trial() && calls==2 && reported==816000000);
    reset(); fault=11; assert(!r5s_armclk_trial() && calls==2 && r5s_armclk_at(&cru,816));
    reset(); fault=12; assert(!r5s_armclk_trial() && calls==1 && reported==1992000000);
    reset(); fault=13; assert(!r5s_armclk_trial() && calls==2 && reported==816000000);
    reset(); fault=14; assert(!r5s_armclk_trial() && calls==2 && reported==816000000);
#endif
    reset(); fault=4; assert(!r5s_armclk_trial() && calls==2 && r5s_armclk_at(&cru,816));
    reset(); fault=5; assert(!r5s_armclk_trial() && calls==2 && r5s_armclk_at(&cru,816));
    reset(); fault=3; assert(r5s_armclk_trial()==-EIO && calls==2);
}
