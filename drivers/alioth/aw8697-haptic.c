// SPDX-License-Identifier: GPL-2.0-only
/*
 * Awinic AW8697 Linear Resonant Actuator (LRA) Haptic Driver for Redmi K40 (alioth)
 * Supports real on-chip SRAM waveform playback (/vendor/firmware/aw8697_haptic.bin),
 * stock umi CONT mode tuning, awinic_haptic sysfs interface (for hoshikv-vibrator-rs /
 * HyperOS 4 Vibrator HAL), and Linux input FF support.
 *
 * All I2C / firmware / sleep operations execute asynchronously on a dedicated
 * ordered workqueue so sysfs writes (activate/state/rtp) and input FF callbacks
 * never block Vibrator HAL or system_server.
 */

#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/leds.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#define AW8697_REG_ID           0x00
#define AW8697_CHIPID           0x97
#define AW8697_REG_SYSST        0x01
#define AW8697_REG_SYSINT       0x02
#define AW8697_REG_SYSINTM      0x03
#define AW8697_REG_SYSCTRL      0x04
#define AW8697_REG_GO           0x05
#define AW8697_REG_WAVSEQ1      0x07
#define AW8697_REG_WAVSEQ2      0x08
#define AW8697_REG_WAVLOOP1     0x0f
#define AW8697_REG_MAIN_LOOP    0x13
#define AW8697_REG_BASE_ADDRH   0x21
#define AW8697_REG_BASE_ADDRL   0x22
#define AW8697_REG_FIFO_AEH     0x23
#define AW8697_REG_FIFO_AEL     0x24
#define AW8697_REG_FIFO_AFH     0x25
#define AW8697_REG_FIFO_AFL     0x26
#define AW8697_REG_DATCTRL      0x2b
#define AW8697_REG_PWMPRC       0x2d
#define AW8697_REG_PWMDBG       0x2e
#define AW8697_REG_BSTDBG1      0x31
#define AW8697_REG_BSTDBG2      0x32
#define AW8697_REG_BSTDBG3      0x33
#define AW8697_REG_BSTCFG       0x34
#define AW8697_REG_ANADBG       0x35
#define AW8697_REG_DATDBG       0x39
#define AW8697_REG_BSTDBG4      0x3a
#define AW8697_REG_PRLVL        0x3e
#define AW8697_REG_RAMADDRH     0x40
#define AW8697_REG_RAMADDRL     0x41
#define AW8697_REG_RAMDATA      0x42
#define AW8697_REG_BST_AUTO     0x47
#define AW8697_REG_CONT_CTRL    0x48
#define AW8697_REG_F_PRE_H      0x49
#define AW8697_REG_F_PRE_L      0x4a
#define AW8697_REG_TD_H         0x4b
#define AW8697_REG_TD_L         0x4c
#define AW8697_REG_TSET         0x4d
#define AW8697_REG_R_SPARE      0x5d
#define AW8697_REG_DETCTRL      0x5f
#define AW8697_REG_ZC_THRSH_H   0x72
#define AW8697_REG_ZC_THRSH_L   0x73
#define AW8697_REG_BEMF_NUM     0x78
#define AW8697_REG_TIME_NZC     0x7a
#define AW8697_REG_DRV_LVL      0x7b
#define AW8697_REG_DRV_LVL_OV   0x7c

/* Official Awinic AW8697 bitfields (aw8697_reg.h) */
#define AW8697_DATCTRL_FC_1000HZ        (3 << 6)
#define AW8697_DATCTRL_LPF_ENABLE       BIT(5)
#define AW8697_PWMDBG_PWM_MODE_MASK     (3 << 5)
#define AW8697_PWMDBG_PWM_24K           (2 << 5)
#define AW8697_BSTCFG_PEAKCUR_MASK      (7 << 0)
#define AW8697_BSTCFG_PEAKCUR_3P5A      (5 << 0)
#define AW8697_ANADBG_IOC_MASK          (3 << 2)
#define AW8697_ANADBG_IOC_4P65A         (3 << 2)
#define AW8697_BSTDBG4_BSTVOL_MASK      (0x1f << 1)
#define AW8697_DETCTRL_PROTECT_MASK     BIT(5)
#define AW8697_DETCTRL_PROTECT_NO_ACT   BIT(5)
#define AW8697_PWMPRC_PRC_MASK          BIT(7)
#define AW8697_PRLVL_PR_MASK            BIT(7)
#define AW8697_CONT_CTRL_ZC_EN          BIT(7)
#define AW8697_CONT_CTRL_CLOSE_PLAY     BIT(3)
#define AW8697_CONT_CTRL_AUTO_BRK_EN    BIT(0)

/* Official Xiaomi umi-q-oss AW8697_REG_SYSCTRL (0x04) bitfields */
#define AW8697_SYSCTRL_RAMINIT_MASK   BIT(5)
#define AW8697_SYSCTRL_RAMINIT_EN     BIT(5)
#define AW8697_SYSCTRL_PLAY_MODE_MASK (BIT(2) | BIT(3))
#define AW8697_SYSCTRL_PLAY_MODE_RAM  (0 << 2)
#define AW8697_SYSCTRL_PLAY_MODE_RTP  (1 << 2)
#define AW8697_SYSCTRL_PLAY_MODE_CONT (2 << 2)
#define AW8697_SYSCTRL_BST_MODE_MASK  BIT(1)
#define AW8697_SYSCTRL_BST_MODE_BOOST BIT(1)
#define AW8697_SYSCTRL_WORK_MODE_MASK BIT(0)
#define AW8697_SYSCTRL_STANDBY        BIT(0)
#define AW8697_SYSCTRL_ACTIVE         0

#define AW8697_RAM_FW_NAME      "aw8697_haptic.bin"
#define AW8697_RAM_FW_NAME_ALT  "aw8697_haptic_a.bin"
#define AW8697_HAPTIC_CMD_READ_REG  0x01
#define AW8697_HAPTIC_CMD_WRITE_REG 0x02
#define AW8697_MAX_FF_EFFECTS   16
#define AW8697_MAX_FW_ATTEMPTS  2
#define AW8697_CUSTOM_DATA_LEN  3
#define AW8697_EFFECT_BOUNDARY  20
#define AW8697_EFFECT_MAX       200

/* Calibrated stock K40 (alioth) X-axis LRA prebaked durations (ms) for effect_id 0..19 */
static const u16 aw8697_prebaked_ms[AW8697_EFFECT_BOUNDARY] = {
	16, 20, 12, 16, 24, 30, 18, 22, 26, 32,
	14, 18, 20, 25, 30, 35, 16, 20, 28, 40,
};

enum aw8697_cmd_type {
	AW8697_CMD_NONE = 0,
	AW8697_CMD_STOP,
	AW8697_CMD_ACTIVATE,
	AW8697_CMD_RTP,
	AW8697_CMD_FF_PLAY,
	AW8697_CMD_FF_PREBAKED,
	AW8697_CMD_FF_LOOP,
};

struct aw8697_ff_slot {
	u32 duration_ms;
	u32 gain;
	u32 effect_id;
	u16 type;
	bool is_prebaked;
	bool valid;
};

struct aw8697_haptic {
	struct i2c_client *client;
	struct regmap *regmap;
	struct gpio_desc *reset_gpio;
	struct input_dev *input_dev;
	struct led_classdev cdev;
	struct miscdevice miscdev;
	bool misc_registered;
	u8 file_cmd;
	u8 file_reg;
	struct workqueue_struct *wq;
	struct mutex hw_lock;
	spinlock_t state_lock;
	struct hrtimer timer;
	struct work_struct cmd_work;
	struct work_struct stop_work;
	bool removing;

	struct aw8697_ff_slot ff_slots[AW8697_MAX_FF_EFFECTS];
	u32 duration;
	u32 gain;
	u32 vmax;
	u32 index;
	u32 f0;
	u32 osc_cali_data;
	u32 ram_vbat_comp;
	u32 activate_mode;
	u32 effect_id;
	u32 auto_boost;
	u32 ram_waves;

	enum aw8697_cmd_type pending_cmd;
	u32 pending_val;
	u32 pending_gain;
	u64 play_seq;
	u64 stop_seq;

	unsigned long next_fw_try;
	u8 fw_attempts;
	bool ram_loaded;
	bool active;
};

static bool aw8697_writeable_noinc_reg(struct device *dev, unsigned int reg)
{
	return reg == AW8697_REG_RAMDATA;
}

static const struct regmap_config aw8697_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x7f,
	.writeable_noinc_reg = aw8697_writeable_noinc_reg,
};

static int aw8697_hw_stop(struct aw8697_haptic *h)
{
	int ret;

	h->active = false;
	ret = regmap_write(h->regmap, AW8697_REG_GO, 0x00);
	if (ret) {
		dev_err_ratelimited(&h->client->dev, "aw8697 stop GO failed: %d\n", ret);
		return ret;
	}
	ret = regmap_update_bits(h->regmap, AW8697_REG_SYSCTRL,
				 AW8697_SYSCTRL_RAMINIT_MASK | AW8697_SYSCTRL_WORK_MODE_MASK,
				 AW8697_SYSCTRL_STANDBY);
	if (ret)
		dev_err_ratelimited(&h->client->dev, "aw8697 stop SYSCTRL failed: %d\n", ret);
	return ret;
}

static void aw8697_hw_init(struct aw8697_haptic *h)
{
	/* Stock K40 (alioth) AW8697 analog/boost/PWM init sequence */
	aw8697_hw_stop(h);
	regmap_update_bits(h->regmap, AW8697_REG_PWMDBG,
			   AW8697_PWMDBG_PWM_MODE_MASK, AW8697_PWMDBG_PWM_24K);
	/* Disable motor-protect auto-shutdown while keeping hardware limits */
	regmap_update_bits(h->regmap, AW8697_REG_DETCTRL,
			   AW8697_DETCTRL_PROTECT_MASK, AW8697_DETCTRL_PROTECT_NO_ACT);
	regmap_update_bits(h->regmap, AW8697_REG_PWMPRC, AW8697_PWMPRC_PRC_MASK, 0);
	regmap_update_bits(h->regmap, AW8697_REG_PRLVL, AW8697_PRLVL_PR_MASK, 0);
	/* Boost converter debug/peak current/overcurrent presets */
	regmap_write(h->regmap, AW8697_REG_BSTDBG1, 0x30);
	regmap_write(h->regmap, AW8697_REG_BSTDBG2, 0xeb);
	regmap_write(h->regmap, AW8697_REG_BSTDBG3, 0xd4);
	regmap_write(h->regmap, AW8697_REG_TSET, 0x12);
	regmap_write(h->regmap, AW8697_REG_R_SPARE, 0x68);
	regmap_update_bits(h->regmap, AW8697_REG_ANADBG,
			   AW8697_ANADBG_IOC_MASK, AW8697_ANADBG_IOC_4P65A);
	regmap_update_bits(h->regmap, AW8697_REG_BSTCFG,
			   AW8697_BSTCFG_PEAKCUR_MASK, AW8697_BSTCFG_PEAKCUR_3P5A);
	regmap_update_bits(h->regmap, AW8697_REG_BSTDBG4,
			   AW8697_BSTDBG4_BSTVOL_MASK, (0x11 & 0x1f) << 1);
	regmap_write(h->regmap, AW8697_REG_BST_AUTO, 0x00);
	regmap_write(h->regmap, AW8697_REG_DATDBG, 0x80);
}

static int aw8697_load_ram_fw(struct aw8697_haptic *h, const struct firmware *fw)
{
	const u8 *d;
	u16 chk, calc = 0, base_addr;
	size_t i, off, len;
	int ret;

	if (!fw || fw->size < 64)
		return -EINVAL;

	d = fw->data;
	chk = ((u16)d[0] << 8) | d[1];
	for (i = 2; i < fw->size; i++)
		calc += d[i];
	if (calc != chk) {
		dev_err(&h->client->dev, "aw8697 ram fw checksum mismatch (0x%04x vs 0x%04x)\n",
			calc, chk);
		return -EINVAL;
	}

	base_addr = ((u16)d[2] << 8) | d[3];

	/* Stop & enter ACTIVE + RAMINIT */
	ret = regmap_write(h->regmap, AW8697_REG_GO, 0x00);
	if (ret)
		return ret;
	ret = regmap_update_bits(h->regmap, AW8697_REG_SYSCTRL,
				 AW8697_SYSCTRL_WORK_MODE_MASK, AW8697_SYSCTRL_ACTIVE);
	if (ret)
		return ret;
	usleep_range(2000, 3000);
	ret = regmap_update_bits(h->regmap, AW8697_REG_SYSCTRL,
				 AW8697_SYSCTRL_RAMINIT_MASK, AW8697_SYSCTRL_RAMINIT_EN);
	if (ret)
		goto err_standby;

	/* Program SRAM base address & FIFO watermarks */
	ret = regmap_write(h->regmap, AW8697_REG_BASE_ADDRH, (base_addr >> 8) & 0xff);
	if (ret)
		goto err_standby;
	ret = regmap_write(h->regmap, AW8697_REG_BASE_ADDRL, base_addr & 0xff);
	if (ret)
		goto err_standby;
	ret = regmap_write(h->regmap, AW8697_REG_FIFO_AEH, ((base_addr >> 1) >> 8) & 0xff);
	if (ret)
		goto err_standby;
	ret = regmap_write(h->regmap, AW8697_REG_FIFO_AEL, (base_addr >> 1) & 0xff);
	if (ret)
		goto err_standby;
	ret = regmap_write(h->regmap, AW8697_REG_FIFO_AFH,
			   ((base_addr - (base_addr >> 2)) >> 8) & 0xff);
	if (ret)
		goto err_standby;
	ret = regmap_write(h->regmap, AW8697_REG_FIFO_AFL,
			   (base_addr - (base_addr >> 2)) & 0xff);
	if (ret)
		goto err_standby;

	/* Write SRAM contents starting at base_addr (d[0..1]=chk, d[2..3]=base_addr, d[4..]=SRAM) */
	ret = regmap_write(h->regmap, AW8697_REG_RAMADDRH, (base_addr >> 8) & 0xff);
	if (ret)
		goto err_standby;
	ret = regmap_write(h->regmap, AW8697_REG_RAMADDRL, base_addr & 0xff);
	if (ret)
		goto err_standby;

	off = 4;
	while (off < fw->size) {
		len = min_t(size_t, 32, fw->size - off);
		ret = regmap_noinc_write(h->regmap, AW8697_REG_RAMDATA, d + off, len);
		if (ret) {
			dev_err(&h->client->dev, "aw8697 ram write failed at %zu: %d\n", off, ret);
			goto err_standby;
		}
		off += len;
	}

	regmap_update_bits(h->regmap, AW8697_REG_SYSCTRL,
			   AW8697_SYSCTRL_RAMINIT_MASK | AW8697_SYSCTRL_WORK_MODE_MASK,
			   AW8697_SYSCTRL_STANDBY);

	h->ram_waves = 11;
	h->ram_loaded = true;
	dev_info(&h->client->dev, "aw8697 SRAM firmware loaded (%zu bytes, base=0x%04x, %u waves)\n",
		 fw->size, base_addr, h->ram_waves);
	return 0;

err_standby:
	regmap_update_bits(h->regmap, AW8697_REG_SYSCTRL,
			   AW8697_SYSCTRL_RAMINIT_MASK | AW8697_SYSCTRL_WORK_MODE_MASK,
			   AW8697_SYSCTRL_STANDBY);
	return ret;
}

static void aw8697_ensure_ram_loaded(struct aw8697_haptic *h)
{
	const struct firmware *fw = NULL;
	int ret;

	if (h->ram_loaded || h->fw_attempts >= AW8697_MAX_FW_ATTEMPTS)
		return;
	if (h->fw_attempts > 0 && time_before(jiffies, h->next_fw_try))
		return;

	h->fw_attempts++;
	h->next_fw_try = jiffies + msecs_to_jiffies(30000);

	ret = firmware_request_nowarn(&fw, AW8697_RAM_FW_NAME, &h->client->dev);
	if (ret != 0 || !fw)
		ret = firmware_request_nowarn(&fw, AW8697_RAM_FW_NAME_ALT, &h->client->dev);
	if (ret == 0 && fw) {
		aw8697_load_ram_fw(h, fw);
		release_firmware(fw);
	}
}

static void aw8697_hw_play_ram(struct aw8697_haptic *h, u32 wave_id)
{
	u32 bst_vol, gain, vmax;
	unsigned int sysint = 0;
	int ret;

	aw8697_ensure_ram_loaded(h);
	if (!h->ram_loaded)
		return;

	if (wave_id == 0)
		wave_id = 1;
	if (wave_id > h->ram_waves)
		wave_id = ((wave_id - 1) % h->ram_waves) + 1;

	/*
	 * Redmi K40 (alioth) X-axis LRA SRAM click boost: stock alioth-sm8250.dtsi
	 * specifies vib_bst_vol_default/ram/rtp = 0x11 (8.1V), clamped to 0x10..0x14
	 * with PEAKCUR_LIMIT = 0x60 (2.25A) in BSTCFG[7:5] to avoid over-driving LRA.
	 */
	vmax = READ_ONCE(h->vmax);
	if (vmax <= 0x1f && vmax >= 0x04)
		bst_vol = clamp_t(u32, vmax, 0x10, 0x14);
	else if (vmax > 0x1f)
		bst_vol = clamp_t(u32, vmax >> 2, 0x10, 0x14);
	else
		bst_vol = 0x11;

	gain = clamp_t(u32, READ_ONCE(h->gain), 0x18, 0x80);

	/* Per AW8697 datasheet: enter STANDBY cleanly before changing play mode */
	ret = aw8697_hw_stop(h);
	if (ret)
		return;
	ret = regmap_read(h->regmap, AW8697_REG_SYSINT, &sysint);
	if (ret)
		goto err_io;
	usleep_range(1000, 1500);

	ret = regmap_update_bits(h->regmap, AW8697_REG_SYSCTRL,
				 AW8697_SYSCTRL_RAMINIT_MASK |
				 AW8697_SYSCTRL_PLAY_MODE_MASK |
				 AW8697_SYSCTRL_BST_MODE_MASK |
				 AW8697_SYSCTRL_WORK_MODE_MASK,
				 AW8697_SYSCTRL_PLAY_MODE_RAM |
				 AW8697_SYSCTRL_BST_MODE_BOOST |
				 AW8697_SYSCTRL_ACTIVE);
	if (ret)
		goto err_io;

	ret = regmap_update_bits(h->regmap, AW8697_REG_BSTDBG4,
				 AW8697_BSTDBG4_BSTVOL_MASK, (bst_vol & 0x1f) << 1);
	if (ret)
		goto err_io;
	ret = regmap_update_bits(h->regmap, AW8697_REG_BSTCFG,
				 AW8697_BSTCFG_PEAKCUR_MASK, AW8697_BSTCFG_PEAKCUR_3P5A);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_DATDBG, gain);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_WAVSEQ1, wave_id & 0x7f);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_WAVSEQ2, 0x00);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_WAVLOOP1, 0x00);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_MAIN_LOOP, 0x00);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_GO, 0x01);
	if (ret)
		goto err_io;

	WRITE_ONCE(h->play_seq, READ_ONCE(h->play_seq) + 1);
	h->active = true;
	/* Safety auto-standby after waveform finishes */
	hrtimer_start(&h->timer, ms_to_ktime(80), HRTIMER_MODE_REL);
	return;

err_io:
	h->active = false;
	dev_err_ratelimited(&h->client->dev, "aw8697 play_ram I2C error: %d\n", ret);
}

static void aw8697_hw_play_ram_loop(struct aw8697_haptic *h, u32 duration_ms)
{
	u32 bst_vol, gain, vmax;
	unsigned int sysint = 0;
	int ret;

	if (duration_ms == 0) {
		aw8697_hw_stop(h);
		return;
	}
	if (duration_ms > 5000)
		duration_ms = 5000;

	aw8697_ensure_ram_loaded(h);
	if (!h->ram_loaded)
		return;

	vmax = READ_ONCE(h->vmax);
	if (vmax <= 0x1f && vmax >= 0x04)
		bst_vol = clamp_t(u32, vmax, 0x10, 0x14);
	else if (vmax > 0x1f)
		bst_vol = clamp_t(u32, vmax >> 2, 0x10, 0x14);
	else
		bst_vol = 0x11;

	gain = clamp_t(u32, READ_ONCE(h->gain), 0x18, 0x80);

	ret = aw8697_hw_stop(h);
	if (ret)
		return;
	ret = regmap_read(h->regmap, AW8697_REG_SYSINT, &sysint);
	if (ret)
		goto err_io;
	usleep_range(1000, 1500);

	ret = regmap_update_bits(h->regmap, AW8697_REG_SYSCTRL,
				 AW8697_SYSCTRL_RAMINIT_MASK |
				 AW8697_SYSCTRL_PLAY_MODE_MASK |
				 AW8697_SYSCTRL_BST_MODE_MASK |
				 AW8697_SYSCTRL_WORK_MODE_MASK,
				 AW8697_SYSCTRL_PLAY_MODE_RAM |
				 AW8697_SYSCTRL_BST_MODE_BOOST |
				 AW8697_SYSCTRL_ACTIVE);
	if (ret)
		goto err_io;

	ret = regmap_update_bits(h->regmap, AW8697_REG_BSTDBG4,
				 AW8697_BSTDBG4_BSTVOL_MASK, (bst_vol & 0x1f) << 1);
	if (ret)
		goto err_io;
	ret = regmap_update_bits(h->regmap, AW8697_REG_BSTCFG,
				 AW8697_BSTCFG_PEAKCUR_MASK, AW8697_BSTCFG_PEAKCUR_3P5A);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_DATDBG, gain);
	if (ret)
		goto err_io;
	/* Repeat calibrated SRAM wave #1 (stock K40 RAM_LOOP_MODE) */
	ret = regmap_write(h->regmap, AW8697_REG_WAVSEQ1, 0x01);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_WAVSEQ2, 0x00);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_WAVLOOP1, 0x0f);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_MAIN_LOOP, 0x00);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_GO, 0x01);
	if (ret)
		goto err_io;

	WRITE_ONCE(h->play_seq, READ_ONCE(h->play_seq) + 1);
	h->active = true;
	hrtimer_start(&h->timer, ms_to_ktime(duration_ms), HRTIMER_MODE_REL);
	return;

err_io:
	h->active = false;
	dev_err_ratelimited(&h->client->dev, "aw8697 play_ram_loop I2C error: %d\n", ret);
}

static void aw8697_hw_play_cont(struct aw8697_haptic *h, u32 duration_ms)
{
	u32 drv_lvl;
	unsigned int sysint = 0;
	int ret;

	if (duration_ms == 0) {
		aw8697_hw_stop(h);
		return;
	}
	if (duration_ms > 5000)
		duration_ms = 5000;

	/* Stock umi DT uses vib_cont_drv_lev=0x26, vib_cont_drv_lvl_ov=0x32, bst_vol=0x0c */
	drv_lvl = (READ_ONCE(h->gain) * 0x36) / 0x80;
	if (drv_lvl < 0x16)
		drv_lvl = 0x16;
	if (drv_lvl > 0x36)
		drv_lvl = 0x36;

	ret = aw8697_hw_stop(h);
	if (ret)
		return;
	ret = regmap_read(h->regmap, AW8697_REG_SYSINT, &sysint);
	if (ret)
		goto err_io;
	usleep_range(1000, 1500);

	ret = regmap_update_bits(h->regmap, AW8697_REG_SYSCTRL,
				 AW8697_SYSCTRL_RAMINIT_MASK |
				 AW8697_SYSCTRL_PLAY_MODE_MASK |
				 AW8697_SYSCTRL_BST_MODE_MASK |
				 AW8697_SYSCTRL_WORK_MODE_MASK,
				 AW8697_SYSCTRL_PLAY_MODE_CONT |
				 AW8697_SYSCTRL_BST_MODE_BOOST |
				 AW8697_SYSCTRL_ACTIVE);
	if (ret)
		goto err_io;

	/* Stock K40 (alioth) 170 Hz LRA CONT sequence (vib_f0_pre = 0x06a4, vmax = 0x11) */
	ret = regmap_update_bits(h->regmap, AW8697_REG_BSTDBG4,
				 AW8697_BSTDBG4_BSTVOL_MASK, (0x11 & 0x1f) << 1);
	if (ret)
		goto err_io;
	ret = regmap_update_bits(h->regmap, AW8697_REG_BSTCFG,
				 AW8697_BSTCFG_PEAKCUR_MASK, AW8697_BSTCFG_PEAKCUR_3P5A);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_DATCTRL,
			   AW8697_DATCTRL_FC_1000HZ | AW8697_DATCTRL_LPF_ENABLE);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_F_PRE_H, 0x06);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_F_PRE_L, 0xa4);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_CONT_CTRL,
			   AW8697_CONT_CTRL_ZC_EN | AW8697_CONT_CTRL_CLOSE_PLAY |
			   AW8697_CONT_CTRL_AUTO_BRK_EN);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_TD_H, 0x00);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_TD_L, 0xf0);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_TSET, 0x12);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_ZC_THRSH_H, 0x08);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_ZC_THRSH_L, 0xf8);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_BEMF_NUM, 0x05);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_TIME_NZC, 0x23);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_DRV_LVL, drv_lvl);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_DRV_LVL_OV, 0x32);
	if (ret)
		goto err_io;
	ret = regmap_write(h->regmap, AW8697_REG_GO, 0x01);
	if (ret)
		goto err_io;

	WRITE_ONCE(h->play_seq, READ_ONCE(h->play_seq) + 1);
	h->active = true;
	hrtimer_start(&h->timer, ms_to_ktime(duration_ms), HRTIMER_MODE_REL);
	return;

err_io:
	h->active = false;
	dev_err_ratelimited(&h->client->dev, "aw8697 play_cont I2C error: %d\n", ret);
}

static enum hrtimer_restart aw8697_timer_cb(struct hrtimer *timer)
{
	struct aw8697_haptic *h = container_of(timer, struct aw8697_haptic, timer);

	WRITE_ONCE(h->stop_seq, READ_ONCE(h->play_seq));
	if (!READ_ONCE(h->removing) && h->wq)
		queue_work(h->wq, &h->stop_work);
	return HRTIMER_NORESTART;
}

static void aw8697_stop_work_fn(struct work_struct *work)
{
	struct aw8697_haptic *h = container_of(work, struct aw8697_haptic, stop_work);

	mutex_lock(&h->hw_lock);
	if (READ_ONCE(h->stop_seq) == READ_ONCE(h->play_seq))
		aw8697_hw_stop(h);
	mutex_unlock(&h->hw_lock);
}

static void aw8697_cmd_work_fn(struct work_struct *work)
{
	struct aw8697_haptic *h = container_of(work, struct aw8697_haptic, cmd_work);
	enum aw8697_cmd_type cmd;
	u32 val, gain, duration, activate_mode, effect_id, index;
	unsigned long flags;

	spin_lock_irqsave(&h->state_lock, flags);
	cmd = h->pending_cmd;
	val = h->pending_val;
	gain = h->pending_gain;
	h->pending_cmd = AW8697_CMD_NONE;
	spin_unlock_irqrestore(&h->state_lock, flags);

	if (cmd == AW8697_CMD_NONE)
		return;

	mutex_lock(&h->hw_lock);
	hrtimer_cancel(&h->timer);

	switch (cmd) {
	case AW8697_CMD_STOP:
		WRITE_ONCE(h->play_seq, READ_ONCE(h->play_seq) + 1);
		aw8697_hw_stop(h);
		break;

	case AW8697_CMD_ACTIVATE:
		duration = READ_ONCE(h->duration);
		activate_mode = READ_ONCE(h->activate_mode);
		effect_id = READ_ONCE(h->effect_id);
		index = READ_ONCE(h->index);
		if (activate_mode == 1 || effect_id > 0 || duration <= 35) {
			aw8697_ensure_ram_loaded(h);
			if (h->ram_loaded)
				aw8697_hw_play_ram(h, effect_id ? effect_id :
						      (index ? index : 2));
			else
				aw8697_hw_play_cont(h, duration ? duration : 20);
		} else {
			aw8697_hw_play_cont(h, duration ? duration : 30);
		}
		break;

	case AW8697_CMD_RTP:
		aw8697_ensure_ram_loaded(h);
		if (h->ram_loaded)
			aw8697_hw_play_ram(h, val);
		else
			aw8697_hw_play_cont(h, 30);
		break;

	case AW8697_CMD_FF_PREBAKED:
		if (gain)
			WRITE_ONCE(h->gain, gain);
		WRITE_ONCE(h->effect_id, val);
		aw8697_ensure_ram_loaded(h);
		if (h->ram_loaded && h->ram_waves > 0) {
			u32 wave = (val < h->ram_waves) ? (val + 1) :
				   ((val % h->ram_waves) + 1);
			aw8697_hw_play_ram(h, wave);
		} else {
			aw8697_hw_play_cont(h, 20);
		}
		break;

	case AW8697_CMD_FF_LOOP:
	case AW8697_CMD_FF_PLAY:
		if (gain)
			WRITE_ONCE(h->gain, gain);
		WRITE_ONCE(h->duration, val);
		if (val == 0) {
			WRITE_ONCE(h->play_seq, READ_ONCE(h->play_seq) + 1);
			aw8697_hw_stop(h);
		} else if (val <= 35) {
			aw8697_ensure_ram_loaded(h);
			effect_id = READ_ONCE(h->effect_id);
			if (h->ram_loaded)
				aw8697_hw_play_ram(h, effect_id ? effect_id : 2);
			else
				aw8697_hw_play_cont(h, val);
		} else {
			aw8697_ensure_ram_loaded(h);
			if (h->ram_loaded)
				aw8697_hw_play_ram_loop(h, val);
			else
				aw8697_hw_play_cont(h, val);
		}
		break;

	default:
		break;
	}

	mutex_unlock(&h->hw_lock);
}

static void aw8697_submit_cmd(struct aw8697_haptic *h, enum aw8697_cmd_type cmd,
			      u32 val, u32 gain)
{
	unsigned long flags;

	spin_lock_irqsave(&h->state_lock, flags);
	h->pending_cmd = cmd;
	h->pending_val = val;
	h->pending_gain = gain;
	spin_unlock_irqrestore(&h->state_lock, flags);

	if (!READ_ONCE(h->removing) && h->wq)
		queue_work(h->wq, &h->cmd_work);
}

static int aw8697_ff_upload(struct input_dev *dev, struct ff_effect *effect,
			    struct ff_effect *old)
{
	struct aw8697_haptic *h = input_get_drvdata(dev);
	s16 custom_data[AW8697_CUSTOM_DATA_LEN] = { 0 };
	u32 mag = 0, gain, dur, eff_id = 0;
	bool is_prebaked = false;
	unsigned long flags;

	if (effect->id < 0 || effect->id >= AW8697_MAX_FF_EFFECTS)
		return -EINVAL;

	switch (effect->type) {
	case FF_RUMBLE:
		mag = effect->u.rumble.strong_magnitude ?: effect->u.rumble.weak_magnitude;
		dur = effect->replay.length ? effect->replay.length : 20;
		break;
	case FF_PERIODIC:
		mag = abs(effect->u.periodic.magnitude) * 2;
		dur = effect->replay.length ? effect->replay.length : 20;
		/*
		 * Stock Xiaomi/QTI vibratorfeature-hal-service protocol:
		 * userspace passes custom_data[0] = effect_id via EVIOCSFF and
		 * reads back duration in custom_data[1] (s) and custom_data[2] (ms).
		 */
		if (effect->u.periodic.waveform == FF_CUSTOM &&
		    effect->u.periodic.custom_data &&
		    effect->u.periodic.custom_len >= AW8697_CUSTOM_DATA_LEN) {
			u32 play_ms;

			if (copy_from_user(custom_data, effect->u.periodic.custom_data,
					   sizeof(custom_data)))
				return -EFAULT;
			if (custom_data[0] < 0 || custom_data[0] > AW8697_EFFECT_MAX)
				return 0;
			eff_id = (u32)custom_data[0];
			is_prebaked = true;
			if (eff_id < AW8697_EFFECT_BOUNDARY)
				play_ms = aw8697_prebaked_ms[eff_id];
			else
				play_ms = 40;
			dur = play_ms;
			custom_data[1] = (s16)(play_ms / 1000);
			custom_data[2] = (s16)play_ms;
			if (copy_to_user(effect->u.periodic.custom_data, custom_data,
					 sizeof(custom_data)))
				return -EFAULT;
		}
		break;
	case FF_CONSTANT:
		mag = abs(effect->u.constant.level) * 2;
		dur = effect->replay.length ? effect->replay.length : 20;
		break;
	default:
		mag = 0x8000;
		dur = effect->replay.length ? effect->replay.length : 20;
		break;
	}

	if (mag > 0xffff)
		mag = 0xffff;

	gain = mag ? (mag * 0x80) / 0xffff : READ_ONCE(h->gain);
	gain = clamp_t(u32, gain, 0x18, 0x80);

	spin_lock_irqsave(&h->state_lock, flags);
	h->ff_slots[effect->id].duration_ms = dur;
	h->ff_slots[effect->id].gain = gain;
	h->ff_slots[effect->id].effect_id = eff_id;
	h->ff_slots[effect->id].type = effect->type;
	h->ff_slots[effect->id].is_prebaked = is_prebaked;
	h->ff_slots[effect->id].valid = true;
	spin_unlock_irqrestore(&h->state_lock, flags);
	return 0;
}

static int aw8697_ff_playback(struct input_dev *dev, int effect_id, int val)
{
	struct aw8697_haptic *h = input_get_drvdata(dev);
	unsigned long flags;
	u32 dur = 0, gain = 0x60, eff_id = 0;
	u16 type = 0;
	bool valid = false, is_prebaked = false;

	if (effect_id < 0 || effect_id >= AW8697_MAX_FF_EFFECTS)
		return -EINVAL;

	if (val > 0) {
		spin_lock_irqsave(&h->state_lock, flags);
		valid = h->ff_slots[effect_id].valid;
		if (valid) {
			dur = h->ff_slots[effect_id].duration_ms;
			gain = h->ff_slots[effect_id].gain;
			eff_id = h->ff_slots[effect_id].effect_id;
			type = h->ff_slots[effect_id].type;
			is_prebaked = h->ff_slots[effect_id].is_prebaked;
		}
		spin_unlock_irqrestore(&h->state_lock, flags);
		if (valid) {
			if (is_prebaked)
				aw8697_submit_cmd(h, AW8697_CMD_FF_PREBAKED, eff_id, gain);
			else if (type == FF_CONSTANT)
				aw8697_submit_cmd(h, AW8697_CMD_FF_LOOP, dur, gain);
			else
				aw8697_submit_cmd(h, AW8697_CMD_FF_PLAY, dur, gain);
		}
	} else {
		aw8697_submit_cmd(h, AW8697_CMD_STOP, 0, 0);
	}
	return 0;
}

static int aw8697_ff_erase(struct input_dev *dev, int effect_id)
{
	struct aw8697_haptic *h = input_get_drvdata(dev);
	unsigned long flags;

	if (effect_id >= 0 && effect_id < AW8697_MAX_FF_EFFECTS) {
		spin_lock_irqsave(&h->state_lock, flags);
		h->ff_slots[effect_id].valid = false;
		spin_unlock_irqrestore(&h->state_lock, flags);
	}
	return 0;
}

static void aw8697_ff_set_gain(struct input_dev *dev, u16 gain)
{
	struct aw8697_haptic *h = input_get_drvdata(dev);
	u32 scaled;

	if (gain >= 0x7fff)
		scaled = 0x80;
	else
		scaled = (u32)gain * 0x80 / 0x7fff;

	WRITE_ONCE(h->gain, clamp_t(u32, scaled, 0x10, 0x80));
}

/*
 * Resolve struct aw8697_haptic * safely whether the sysfs attribute is accessed
 * on the I2C device (/sys/bus/i2c/devices/2-005a/*) or on the LED vibrator class
 * device (/sys/class/leds/vibrator/*, whose dev_get_drvdata() holds &h->cdev).
 */
static inline struct aw8697_haptic *aw8697_from_dev(struct device *dev)
{
	if (!dev->bus && dev->parent)
		return dev_get_drvdata(dev->parent);
	return dev_get_drvdata(dev);
}

/* --- awinic_haptic sysfs attributes --- */
static ssize_t activate_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%d\n", READ_ONCE(h->active) ? 1 : 0);
}

static ssize_t activate_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;

	aw8697_submit_cmd(h, val ? AW8697_CMD_ACTIVATE : AW8697_CMD_STOP, 0, 0);
	return count;
}
static DEVICE_ATTR(activate, 0664, activate_show, activate_store);

static ssize_t duration_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%u\n", READ_ONCE(h->duration));
}

static ssize_t duration_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	WRITE_ONCE(h->duration, val);
	return count;
}
static DEVICE_ATTR(duration, 0664, duration_show, duration_store);

static ssize_t gain_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "0x%02x\n", READ_ONCE(h->gain));
}

static ssize_t gain_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	if (val > 0x80)
		val = 0x80;
	WRITE_ONCE(h->gain, val);
	return count;
}
static DEVICE_ATTR(gain, 0664, gain_show, gain_store);

static ssize_t vmax_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "0x%02x\n", READ_ONCE(h->vmax));
}

static ssize_t vmax_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	WRITE_ONCE(h->vmax, val);
	return count;
}
static DEVICE_ATTR(vmax, 0664, vmax_show, vmax_store);

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%d\n", READ_ONCE(h->active) ? 1 : 0);
}

static ssize_t state_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	return activate_store(dev, attr, buf, count);
}
static DEVICE_ATTR(state, 0664, state_show, state_store);

static ssize_t index_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%u\n", READ_ONCE(h->index));
}

static ssize_t index_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	WRITE_ONCE(h->index, val);
	WRITE_ONCE(h->effect_id, val);
	return count;
}
static DEVICE_ATTR(index, 0664, index_show, index_store);

static ssize_t ram_vbat_comp_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%u\n", READ_ONCE(h->ram_vbat_comp));
}

static ssize_t ram_vbat_comp_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	WRITE_ONCE(h->ram_vbat_comp, val ? 1 : 0);
	return count;
}
static DEVICE_ATTR(ram_vbat_comp, 0664, ram_vbat_comp_show, ram_vbat_comp_store);

static ssize_t activate_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%u\n", READ_ONCE(h->activate_mode));
}

static ssize_t activate_mode_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	WRITE_ONCE(h->activate_mode, val);
	return count;
}
static DEVICE_ATTR(activate_mode, 0664, activate_mode_show, activate_mode_store);

static ssize_t effect_id_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%u\n", READ_ONCE(h->effect_id));
}

static ssize_t effect_id_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	WRITE_ONCE(h->effect_id, val);
	return count;
}
static DEVICE_ATTR(effect_id, 0664, effect_id_show, effect_id_store);

static ssize_t auto_boost_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%u\n", READ_ONCE(h->auto_boost));
}

static ssize_t auto_boost_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	WRITE_ONCE(h->auto_boost, val ? 1 : 0);
	return count;
}
static DEVICE_ATTR(auto_boost, 0664, auto_boost_show, auto_boost_store);

static ssize_t seq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "seq1: 0x%02x\n", READ_ONCE(h->effect_id) & 0x7f);
}

static ssize_t seq_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int slot, val;

	if (sscanf(buf, "%x %x", &slot, &val) == 2 && slot == 0)
		WRITE_ONCE(h->effect_id, val);
	return count;
}
static DEVICE_ATTR(seq, 0664, seq_show, seq_store);

static ssize_t loop_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "loop1: 0x00\n");
}

static ssize_t loop_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR(loop, 0664, loop_show, loop_store);

static ssize_t rtp_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0\n");
}

static ssize_t rtp_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;
	if (val)
		aw8697_submit_cmd(h, AW8697_CMD_RTP, val, 0);
	else
		aw8697_submit_cmd(h, AW8697_CMD_STOP, 0, 0);
	return count;
}
static DEVICE_ATTR(rtp, 0664, rtp_show, rtp_store);

static ssize_t f0_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%u\n", READ_ONCE(h->f0));
}
static DEVICE_ATTR_RO(f0);

static ssize_t f0_value_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%u\n", READ_ONCE(h->f0));
}
static DEVICE_ATTR_RO(f0_value);

static ssize_t f0_save_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%u\n", READ_ONCE(h->f0));
}

static ssize_t f0_save_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	u32 val;

	if (kstrtou32(buf, 0, &val) == 0 && val > 0)
		WRITE_ONCE(h->f0, val);
	return count;
}
static DEVICE_ATTR(f0_save, 0664, f0_save_show, f0_save_store);

static ssize_t osc_save_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	return sysfs_emit(buf, "%u\n", READ_ONCE(h->osc_cali_data));
}

static ssize_t osc_save_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct aw8697_haptic *h = aw8697_from_dev(dev);
	u32 val;

	if (kstrtou32(buf, 0, &val) == 0)
		WRITE_ONCE(h->osc_cali_data, val);
	return count;
}
static DEVICE_ATTR(osc_save, 0664, osc_save_show, osc_save_store);

static ssize_t custom_wave_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "0\n");
}

static ssize_t custom_wave_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR(custom_wave, 0664, custom_wave_show, custom_wave_store);

static struct attribute *aw8697_attrs[] = {
	&dev_attr_activate.attr,
	&dev_attr_duration.attr,
	&dev_attr_gain.attr,
	&dev_attr_vmax.attr,
	&dev_attr_state.attr,
	&dev_attr_index.attr,
	&dev_attr_ram_vbat_comp.attr,
	&dev_attr_activate_mode.attr,
	&dev_attr_effect_id.attr,
	&dev_attr_auto_boost.attr,
	&dev_attr_seq.attr,
	&dev_attr_loop.attr,
	&dev_attr_rtp.attr,
	&dev_attr_f0.attr,
	&dev_attr_f0_value.attr,
	&dev_attr_f0_save.attr,
	&dev_attr_osc_save.attr,
	&dev_attr_custom_wave.attr,
	NULL,
};

static const struct attribute_group aw8697_attr_group = {
	.attrs = aw8697_attrs,
};

static const struct attribute_group *aw8697_led_groups[] = {
	&aw8697_attr_group,
	NULL,
};

static void aw8697_led_brightness_set(struct led_classdev *cdev,
				      enum led_brightness level)
{
	struct aw8697_haptic *h = container_of(cdev, struct aw8697_haptic, cdev);

	if (level == LED_OFF)
		aw8697_submit_cmd(h, AW8697_CMD_STOP, 0, 0);
	else
		aw8697_submit_cmd(h, AW8697_CMD_ACTIVATE, 0, 0);
}

static int aw8697_file_open(struct inode *inode, struct file *filp)
{
	struct miscdevice *mdev = filp->private_data;
	struct aw8697_haptic *h = container_of(mdev, struct aw8697_haptic, miscdev);

	filp->private_data = h;
	return 0;
}

static ssize_t aw8697_file_read(struct file *filp, char __user *buff,
				size_t len, loff_t *offset)
{
	struct aw8697_haptic *h = filp->private_data;
	u8 kbuf[64];
	size_t n = min_t(size_t, len, sizeof(kbuf));
	unsigned int val = 0;
	size_t i;

	if (!n)
		return 0;

	mutex_lock(&h->hw_lock);
	if (h->file_cmd == AW8697_HAPTIC_CMD_READ_REG) {
		for (i = 0; i < n; i++) {
			regmap_read(h->regmap, h->file_reg + i, &val);
			kbuf[i] = val & 0xff;
		}
	} else {
		memset(kbuf, 0, n);
	}
	mutex_unlock(&h->hw_lock);

	if (copy_to_user(buff, kbuf, n))
		return -EFAULT;
	return n;
}

static ssize_t aw8697_file_write(struct file *filp, const char __user *buff,
				 size_t len, loff_t *off)
{
	struct aw8697_haptic *h = filp->private_data;
	u8 kbuf[64];
	size_t n = min_t(size_t, len, sizeof(kbuf));
	size_t i;

	if (n < 2)
		return len;
	if (copy_from_user(kbuf, buff, n))
		return -EFAULT;

	mutex_lock(&h->hw_lock);
	h->file_cmd = kbuf[0];
	if (h->file_cmd == AW8697_HAPTIC_CMD_READ_REG) {
		h->file_reg = kbuf[1];
	} else if (h->file_cmd == AW8697_HAPTIC_CMD_WRITE_REG && n > 2) {
		for (i = 0; i < n - 2; i++)
			regmap_write(h->regmap, kbuf[1] + i, kbuf[2 + i]);
	}
	mutex_unlock(&h->hw_lock);
	return len;
}

static long aw8697_file_ioctl(struct file *filp, unsigned int cmd,
			      unsigned long arg)
{
	return 0;
}

static const struct file_operations aw8697_fops = {
	.owner = THIS_MODULE,
	.open = aw8697_file_open,
	.read = aw8697_file_read,
	.write = aw8697_file_write,
	.unlocked_ioctl = aw8697_file_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static int aw8697_probe(struct i2c_client *client)
{
	struct aw8697_haptic *h;
	unsigned int chipid = 0;
	int ret;

	h = devm_kzalloc(&client->dev, sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;

	h->wq = alloc_ordered_workqueue("aw8697_haptic", WQ_HIGHPRI);
	if (!h->wq)
		return -ENOMEM;

	h->client = client;
	h->gain = 0x80;
	h->vmax = 0x11;
	h->f0 = 1700;
	h->duration = 20;
	h->activate_mode = 1;
	h->effect_id = 2;
	h->auto_boost = 1;
	mutex_init(&h->hw_lock);
	spin_lock_init(&h->state_lock);
	INIT_WORK(&h->cmd_work, aw8697_cmd_work_fn);
	INIT_WORK(&h->stop_work, aw8697_stop_work_fn);
	hrtimer_setup(&h->timer, aw8697_timer_cb, CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	h->reset_gpio = devm_gpiod_get_optional(&client->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(h->reset_gpio)) {
		ret = PTR_ERR(h->reset_gpio);
		goto err_wq;
	}

	if (h->reset_gpio) {
		gpiod_set_value_cansleep(h->reset_gpio, 0);
		usleep_range(1000, 2000);
		gpiod_set_value_cansleep(h->reset_gpio, 1);
		usleep_range(3500, 4500);
	}

	h->regmap = devm_regmap_init_i2c(client, &aw8697_regmap_config);
	if (IS_ERR(h->regmap)) {
		ret = PTR_ERR(h->regmap);
		goto err_wq;
	}

	ret = regmap_read(h->regmap, AW8697_REG_ID, &chipid);
	if (ret) {
		dev_err(&client->dev, "failed to read chipid: %d\n", ret);
		goto err_wq;
	}
	if (chipid != AW8697_CHIPID)
		dev_warn(&client->dev, "unexpected chipid 0x%02x (expected 0x97)\n", chipid);

	/* Mask interrupts and apply stock K40 AW8697 analog/boost/PWM init */
	regmap_write(h->regmap, AW8697_REG_SYSINTM, 0xff);
	aw8697_hw_init(h);

	i2c_set_clientdata(client, h);
	strscpy(client->name, "aw8697_haptic", sizeof(client->name));

	ret = devm_device_add_group(&client->dev, &aw8697_attr_group);
	if (ret)
		goto err_wq;

	h->input_dev = devm_input_allocate_device(&client->dev);
	if (!h->input_dev) {
		ret = -ENOMEM;
		goto err_wq;
	}

	h->input_dev->name = "awinic_haptic";
	h->input_dev->id.bustype = BUS_I2C;
	h->input_dev->dev.parent = &client->dev;
	input_set_drvdata(h->input_dev, h);
	input_set_capability(h->input_dev, EV_FF, FF_RUMBLE);
	input_set_capability(h->input_dev, EV_FF, FF_PERIODIC);
	input_set_capability(h->input_dev, EV_FF, FF_CONSTANT);
	input_set_capability(h->input_dev, EV_FF, FF_CUSTOM);
	input_set_capability(h->input_dev, EV_FF, FF_GAIN);

	ret = input_ff_create(h->input_dev, AW8697_MAX_FF_EFFECTS);
	if (ret)
		goto err_wq;

	h->input_dev->ff->upload = aw8697_ff_upload;
	h->input_dev->ff->playback = aw8697_ff_playback;
	h->input_dev->ff->erase = aw8697_ff_erase;
	h->input_dev->ff->set_gain = aw8697_ff_set_gain;

	ret = input_register_device(h->input_dev);
	if (ret)
		goto err_wq;

	/* Expose standard Android /sys/class/leds/vibrator/* interface */
	h->cdev.name = "vibrator";
	h->cdev.max_brightness = LED_FULL;
	h->cdev.brightness_set = aw8697_led_brightness_set;
	h->cdev.groups = aw8697_led_groups;
	ret = devm_led_classdev_register(&client->dev, &h->cdev);
	if (ret)
		dev_warn(&client->dev, "failed to register leds/vibrator classdev: %d\n", ret);

	/* Expose stock K40 /dev/aw8697_haptic miscdevice */
	h->miscdev.minor = MISC_DYNAMIC_MINOR;
	h->miscdev.name = "aw8697_haptic";
	h->miscdev.fops = &aw8697_fops;
	ret = misc_register(&h->miscdev);
	if (ret == 0)
		h->misc_registered = true;
	else
		dev_warn(&client->dev, "failed to register /dev/aw8697_haptic: %d\n", ret);

	dev_info(&client->dev, "AW8697 haptic ready (chipid=0x%02x, leds/vibrator + misc + FF)\n", chipid);
	return 0;

err_wq:
	destroy_workqueue(h->wq);
	return ret;
}

static void aw8697_remove(struct i2c_client *client)
{
	struct aw8697_haptic *h = i2c_get_clientdata(client);
	unsigned long flags;

	spin_lock_irqsave(&h->state_lock, flags);
	WRITE_ONCE(h->removing, true);
	spin_unlock_irqrestore(&h->state_lock, flags);

	if (h->misc_registered) {
		misc_deregister(&h->miscdev);
		h->misc_registered = false;
	}

	hrtimer_cancel(&h->timer);
	cancel_work_sync(&h->cmd_work);
	cancel_work_sync(&h->stop_work);
	mutex_lock(&h->hw_lock);
	aw8697_hw_stop(h);
	mutex_unlock(&h->hw_lock);
	destroy_workqueue(h->wq);
	h->wq = NULL;
}

static const struct of_device_id aw8697_of_match[] = {
	{ .compatible = "awinic,awinic_haptic" },
	{ .compatible = "awinic,aw8697_haptic" },
	{ .compatible = "awinic,aw8697" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw8697_of_match);

static const struct i2c_device_id aw8697_id[] = {
	{ "aw8697_haptic" },
	{ "awinic_haptic" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw8697_id);

static struct i2c_driver aw8697_driver = {
	.driver = {
		.name = "aw8697_haptic",
		.of_match_table = aw8697_of_match,
	},
	.probe = aw8697_probe,
	.remove = aw8697_remove,
	.id_table = aw8697_id,
};
module_i2c_driver(aw8697_driver);

MODULE_DESCRIPTION("Awinic AW8697 LRA Haptic Driver for Redmi K40 (alioth)");
MODULE_LICENSE("GPL");
