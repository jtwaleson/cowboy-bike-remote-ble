/*
 * Cowboy e-bike remote: one button, a green and a red LED.
 *
 * Pressing the button wakes the remote up, and it starts connecting to the
 * bike while you're still holding it. How long you hold it decides what it
 * does:
 *
 *   short press      toggle the bike on/off
 *   long press       at 1.5 s the red LED flashes once. Let go then (before
 *                    3 s) for the normal speed limit (CONFIG_COWBOY_SPEED_LIMIT).
 *   very long press  keep holding past 3 s: the red LED blinks faster and
 *                    faster until it stays on, and then the speed limit is
 *                    removed and field weakening set (CONFIG_COWBOY_FIELD_
 *                    WEAKENING). Let go while it's blinking to cancel:
 *                    nothing is sent to the bike.
 *   five short presses in a row: setup mode, see below. The first press still
 *                    switches the bike on or off if it's in range.
 *
 * Both the long and very long press switch the bike on first if it's off, and
 * leave it on: the motor controller only listens while the bike is on.
 *
 * While it's busy the green LED blinks briefly. Then:
 *
 *   green for a second           bike switched on or off
 *   green on, then flashes       speed limit set: the very long press's
 *     slowing down               countdown played backwards
 *   green flashes speeding up,   speed limit removed: the countdown played
 *     then on                    again, in green
 *   red for two seconds          didn't work
 *
 * The speed limit patterns only show once the motor controller has the new
 * settings and has saved them in its flash (see persist_motor_settings()).
 *
 * Afterwards the red LED fades out over two seconds, and the remote goes into
 * System OFF until the next press. (If the button is still held by then, it
 * first waits in System OFF for the release, and fades out after that.) Setup
 * mode ends the same way.
 *
 * If it ever starts without a press, it shows why before that fade: one long
 * red flash when the battery went in or its voltage dipped too far, five quick
 * red flashes after a crash. In setup mode, green blinks while a firmware
 * update comes in.
 *
 * Setup mode: the remote learns which bike to control, and its passkey, from
 * the web page in web-key-programming/ over Web Bluetooth. A new remote goes
 * into setup mode when it's powered up and on every press; one that is set up
 * after five short presses. The green LED stays on meanwhile. The page asks
 * the remote to search for bikes, and the remote tries pairing with the bike
 * and passkey you picked: it only keeps them if that works. The passkey can be
 * written, but never read back. A press, or three minutes without anything
 * happening, ends setup mode.
 *
 * Removing the speed limit makes the bike illegal on public roads in the EU.
 *
 * WARNING: hobby code. The GATT handles and commands below are hard-coded for
 * my Cowboy 3 and were found by sniffing the app's traffic.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/init.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/printk.h>

#include <hal/nrf_gpio.h>
#include <hal/nrf_nvmc.h>
#include <hal/nrf_power.h>

#include <app_version.h>
#if defined(CONFIG_BOOTLOADER_MCUBOOT)
#include <zephyr/dfu/mcuboot.h>
#endif
#if defined(CONFIG_MCUMGR_GRP_IMG_STATUS_HOOKS)
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt_callbacks.h>
#endif

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>

#if !DT_NODE_EXISTS(DT_ALIAS(remote_button)) || !DT_NODE_EXISTS(DT_ALIAS(green_led)) ||           \
	!DT_NODE_EXISTS(DT_ALIAS(red_led))
#error "The board needs remote-button, green-led and red-led aliases (see boards/*.overlay)"
#endif

/* Press timing, in milliseconds since waking up. */
#define LONG_PRESS_MS      1500
#define LONG_FLASH_MS      300
#define RAMP_START_MS      3000
/* The very long press countdown: blink half-periods start at this... */
#define RAMP_FIRST_MS      250
/* ...and shrink by this factor each blink, until they're shorter than this. */
#define RAMP_FACTOR_PCT    80
#define RAMP_LAST_MS       30
/* The result ramps: dark before and after, and on this long at the fast end. */
#define RAMP_GAP_MS        500
#define RAMP_HOLD_MS       1000
/* Going to sleep: the red LED fades out over FADE_MS, PWM at 200 Hz. */
#define FADE_MS            2000
#define FADE_PERIOD_US     5000
/* How long to wait for the bike once the press has been decided. */
#define BIKE_TIMEOUT_MS    30000
/* How long the motor controller may take to answer after the bike switched on. */
#define MOTOR_START_MS     10000

/* This many short presses in a row, the first one included, start setup mode. */
#define SETUP_PRESSES      5
/* Presses less than this far apart are in a row. */
#define PRESS_GAP_MS       700
#define DEBOUNCE_MS        20
/* Setup mode ends after this long without anything happening. */
#define SETUP_IDLE_MS      (3 * 60 * 1000)
/* An update has stopped coming in when no piece arrived for this long. */
#define UPLOAD_QUIET_MS    1000
/* How long a search for bikes lasts. */
#define SEARCH_MS          15000

/*
 * Connect with the shortest connection interval, 7.5 ms (the default is
 * 30-50 ms). Pairing takes a handful of round trips, so this speeds it up.
 */
#define FAST_CONN_PARAM BT_LE_CONN_PARAM(6, 6, 0, BT_GAP_MS_TO_CONN_TIMEOUT(4000))

enum gesture {
	GESTURE_SHORT,
	GESTURE_LONG,
	GESTURE_VERY_LONG,
	GESTURE_CANCELLED,
};

static const char *const gesture_names[] = {"short", "long", "very long", "cancelled"};

/* GATT handles on the bike. */
#define HANDLE_ON_OFF      0x19 /* c0b0a001-18eb-499d-b266-2f2910744274 */
#define HANDLE_UART_WRITE  0x38 /* 6e400002-b5a3-f393-e0a9-e50e24dcca9e */
#define HANDLE_UART_NOTIFY 0x3a /* the bike answers here */
#define HANDLE_UART_CCC    0x3b

static const uint8_t write_flash[] = {0x01, 0x10, 0x01, 0xff, 0x00, 0x01, 0x02, 0x7f, 0xff};
static const uint8_t close_flash[] = {0x01, 0x10, 0x01, 0xff, 0x00, 0x01, 0x02, 0x00, 0x00};

static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET(DT_ALIAS(remote_button), gpios);
static const struct gpio_dt_spec green_led = GPIO_DT_SPEC_GET(DT_ALIAS(green_led), gpios);
static const struct gpio_dt_spec red_led = GPIO_DT_SPEC_GET(DT_ALIAS(red_led), gpios);

/*
 * The bike this remote controls, as set up from the web page. It's kept in
 * flash under the settings key "remote/bike". Lock the chip (APPROTECT) to keep
 * the passkey from being read out over the debug port.
 */
struct bike_config {
	uint8_t version;
	bt_addr_le_t address;
	uint32_t passkey;
} __packed;

#define BIKE_CONFIG_VERSION 1

static struct bike_config bike;
static bool have_bike;

/* What to answer when a bike asks for the passkey: the saved one, or one on trial. */
static uint32_t passkey_to_enter;

/*
 * Two threads: the main thread times the press and drives the LEDs, the bike
 * thread connects, pairs and then does what the press asked for. Setup mode
 * runs in the main thread.
 *
 * The Bluetooth callbacks only post events. Sleeping or sending from inside
 * the callbacks can stall the Bluetooth host.
 */
#define EVT_CONNECTED      BIT(0)
#define EVT_SECURED        BIT(1)
#define EVT_SUBSCRIBED     BIT(2)
#define EVT_SENT           BIT(3)
#define EVT_READ           BIT(4)
#define EVT_DISCONNECTED   BIT(5)
#define EVT_FAILED         BIT(6)
#define EVT_PAIRING_FAILED BIT(7)

static K_EVENT_DEFINE(events);

/* The web page connecting to us in setup mode, and going away again. */
#define SETUP_EVT_CONNECTED    BIT(0)
#define SETUP_EVT_DISCONNECTED BIT(1)
#define SETUP_EVT_UPLOADING    BIT(2) /* a piece of a firmware update came in */

static K_EVENT_DEFINE(setup_events);
static atomic_t browser_connected;

#define BIKE_STACK_SIZE 2048
static K_THREAD_STACK_DEFINE(bike_stack, BIKE_STACK_SIZE);
static struct k_thread bike_thread;
static K_SEM_DEFINE(gesture_known, 0, 1);
static K_SEM_DEFINE(bike_done, 0, 1);
static K_SEM_DEFINE(bike_idle, 0, 1);
static enum gesture gesture;
static int bike_result;
static bool bike_finished;

static struct bt_conn *default_conn;
static uint8_t last_disconnect_reason;
static uint8_t pairing_error;
static struct bt_gatt_subscribe_params subscribe_params;
static struct bt_gatt_read_params read_params;
static uint8_t read_data[8];
static uint16_t read_len;
static uint8_t read_err;

/*
 * What happened before this boot, read before any driver touches the
 * registers (they survive the wake-up reset):
 *
 * - The GPIO LATCH register says which pin woke us from System OFF. A quick
 *   tap can be over before the kernel has booted, and then gpio_pin_get()
 *   never sees it.
 * - GPREGRET2 says whether we went to sleep waiting for the button to be
 *   released. Then waking up isn't a press.
 */
#define WAITING_FOR_RELEASE 0xB5

static uint32_t woken_by;
static bool release_wake;

static int read_wake_reason(void)
{
	nrf_gpio_latches_read_and_clear(0, 1, &woken_by);
	release_wake = nrf_power_gpregret_get(NRF_POWER, 1) == WAITING_FOR_RELEASE;
	nrf_power_gpregret_set(NRF_POWER, 1, 0);

	/* Measure how long booting takes, with TIMER4 counting microseconds. */
	NRF_TIMER4->PRESCALER = 4;
	NRF_TIMER4->BITMODE = TIMER_BITMODE_BITMODE_32Bit;
	NRF_TIMER4->TASKS_CLEAR = 1;
	NRF_TIMER4->TASKS_START = 1;
	return 0;
}

static uint32_t boot_us(void)
{
	NRF_TIMER4->TASKS_CAPTURE[0] = 1;
	NRF_TIMER4->TASKS_STOP = 1;
	return NRF_TIMER4->CC[0];
}
SYS_INIT(read_wake_reason, PRE_KERNEL_1, 0);

static int bike_setting_set(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	struct bike_config loaded;
	const char *next;

	if (!settings_name_steq(key, "bike", &next) || next) {
		return -ENOENT;
	}
	if (len != sizeof(loaded) || read_cb(cb_arg, &loaded, sizeof(loaded)) != sizeof(loaded) ||
	    loaded.version != BIKE_CONFIG_VERSION) {
		printk("Ignoring a saved bike I can't read\n");
		return 0;
	}
	bike = loaded;
	have_bike = true;
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(remote, "remote", NULL, bike_setting_set, NULL, NULL);

static void load_bike(void)
{
	int err = settings_subsys_init();

	if (!err) {
		err = settings_load_subtree("remote");
	}
	if (err) {
		printk("Couldn't read the settings (err %d)\n", err);
	}
}

/* Wait for `want`. Gives up early if the link drops or pairing fails. */
static bool wait_for(uint32_t want, k_timeout_t timeout)
{
	uint32_t got = k_event_wait(&events, want | EVT_DISCONNECTED | EVT_FAILED, false, timeout);

	return (got & want) != 0;
}

static bool button_pressed(void)
{
	return gpio_pin_get_dt(&button) > 0;
}

/*
 * Wait `ms` while the button stays pressed. Returns false as soon as it is
 * released (ignoring bounces shorter than 20 ms).
 */
static bool still_held_after(int ms)
{
	for (int t = 0; t < ms; t += 10) {
		if (!button_pressed()) {
			k_msleep(20);
			if (!button_pressed()) {
				return false;
			}
		}
		k_msleep(10);
	}
	return true;
}

static void blink(const struct gpio_dt_spec *led, int times, int on_ms, int off_ms)
{
	for (int i = 0; i < times; i++) {
		gpio_pin_set_dt(led, 1);
		k_msleep(on_ms);
		gpio_pin_set_dt(led, 0);
		k_msleep(off_ms);
	}
}

/*
 * The very long press's countdown, in another LED: flashes speeding up and
 * then on for a second (faster), or the same played backwards. Dark before
 * and after, so it stands apart from the busy blips and the fade-out.
 */
static void ramp(const struct gpio_dt_spec *led, bool faster)
{
	int halves[16];
	int n = 0;

	for (int half = RAMP_FIRST_MS; half >= RAMP_LAST_MS && n < ARRAY_SIZE(halves);
	     half = half * RAMP_FACTOR_PCT / 100) {
		halves[n++] = half;
	}
	k_msleep(RAMP_GAP_MS);
	if (!faster) {
		blink(led, 1, RAMP_HOLD_MS, RAMP_LAST_MS);
	}
	for (int i = 0; i < n; i++) {
		int half = halves[faster ? i : n - 1 - i];

		blink(led, 1, half, half);
	}
	if (faster) {
		blink(led, 1, RAMP_HOLD_MS, 0);
	}
	k_msleep(RAMP_GAP_MS);
}

/* The red LED fades from full to off: going to sleep. Software PWM. */
static void fade_out(void)
{
	const int steps = FADE_MS * 1000 / FADE_PERIOD_US;

	for (int i = steps; i > 0; i--) {
		/* Squared, so it looks like an even fade to the eye. */
		int on_us = FADE_PERIOD_US * i / steps * i / steps;

		if (on_us > 0) {
			gpio_pin_set_dt(&red_led, 1);
			k_busy_wait(on_us);
			gpio_pin_set_dt(&red_led, 0);
		}
		k_busy_wait(FADE_PERIOD_US - on_us);
	}
}

/* Time the press that woke us up, with LED feedback while it's held. */
static enum gesture time_press(void)
{
	bool held;

	if (!still_held_after(LONG_PRESS_MS)) {
		return GESTURE_SHORT;
	}

	/* long press: one red flash */
	gpio_pin_set_dt(&red_led, 1);
	held = still_held_after(LONG_FLASH_MS);
	gpio_pin_set_dt(&red_led, 0);
	if (!held || !still_held_after(RAMP_START_MS - LONG_PRESS_MS - LONG_FLASH_MS)) {
		return GESTURE_LONG;
	}

	/* very long press: count down, blinking faster and faster */
	for (int half = RAMP_FIRST_MS; half >= RAMP_LAST_MS; half = half * RAMP_FACTOR_PCT / 100) {
		gpio_pin_set_dt(&red_led, 1);
		held = still_held_after(half);
		gpio_pin_set_dt(&red_led, 0);
		if (!held || !still_held_after(half)) {
			return GESTURE_CANCELLED;
		}
	}
	gpio_pin_set_dt(&red_led, 1);
	return GESTURE_VERY_LONG;
}

/* Counts presses while the remote is awake anyway, for the five-press signal. */
struct press_counter {
	int count;
	bool down;
	int64_t changed;    /* when `down` last changed */
	int64_t last_press;
};

static void count_presses(struct press_counter *presses)
{
	int64_t now = k_uptime_get();
	bool down = button_pressed();

	if (down != presses->down && now - presses->changed >= DEBOUNCE_MS) {
		presses->down = down;
		presses->changed = now;
		if (down) {
			presses->count++;
			presses->last_press = now;
			printk("Press %d\n", presses->count);
		}
	}
}

static bool setup_requested(const struct press_counter *presses)
{
	return presses && presses->count >= SETUP_PRESSES;
}

/* The five presses are in: green stays on from now on. */
static void show_setup_requested(void)
{
	gpio_pin_set_dt(&red_led, 0);
	gpio_pin_set_dt(&green_led, 1);
}

/* Sleep `ms`, counting presses meanwhile (if `presses`). */
static void watch_presses(struct press_counter *presses, int ms)
{
	if (!presses) {
		k_msleep(ms);
		return;
	}
	for (int t = 0; t < ms && !setup_requested(presses); t += 10) {
		count_presses(presses);
		k_msleep(10);
	}
	if (setup_requested(presses)) {
		show_setup_requested();
	}
}

static uint16_t CRC16(const uint8_t *nData, uint16_t wLength)
{

    // We have to use CRC-16 (Modbus), see https://www.lammertbies.nl/comm/info/crc-calculation
    // This method is taken from https://www.modbustools.com/modbus_crc16.html

    static const uint16_t wCRCTable[] = {
        0X0000, 0XC0C1, 0XC181, 0X0140, 0XC301, 0X03C0, 0X0280, 0XC241,
        0XC601, 0X06C0, 0X0780, 0XC741, 0X0500, 0XC5C1, 0XC481, 0X0440,
        0XCC01, 0X0CC0, 0X0D80, 0XCD41, 0X0F00, 0XCFC1, 0XCE81, 0X0E40,
        0X0A00, 0XCAC1, 0XCB81, 0X0B40, 0XC901, 0X09C0, 0X0880, 0XC841,
        0XD801, 0X18C0, 0X1980, 0XD941, 0X1B00, 0XDBC1, 0XDA81, 0X1A40,
        0X1E00, 0XDEC1, 0XDF81, 0X1F40, 0XDD01, 0X1DC0, 0X1C80, 0XDC41,
        0X1400, 0XD4C1, 0XD581, 0X1540, 0XD701, 0X17C0, 0X1680, 0XD641,
        0XD201, 0X12C0, 0X1380, 0XD341, 0X1100, 0XD1C1, 0XD081, 0X1040,
        0XF001, 0X30C0, 0X3180, 0XF141, 0X3300, 0XF3C1, 0XF281, 0X3240,
        0X3600, 0XF6C1, 0XF781, 0X3740, 0XF501, 0X35C0, 0X3480, 0XF441,
        0X3C00, 0XFCC1, 0XFD81, 0X3D40, 0XFF01, 0X3FC0, 0X3E80, 0XFE41,
        0XFA01, 0X3AC0, 0X3B80, 0XFB41, 0X3900, 0XF9C1, 0XF881, 0X3840,
        0X2800, 0XE8C1, 0XE981, 0X2940, 0XEB01, 0X2BC0, 0X2A80, 0XEA41,
        0XEE01, 0X2EC0, 0X2F80, 0XEF41, 0X2D00, 0XEDC1, 0XEC81, 0X2C40,
        0XE401, 0X24C0, 0X2580, 0XE541, 0X2700, 0XE7C1, 0XE681, 0X2640,
        0X2200, 0XE2C1, 0XE381, 0X2340, 0XE101, 0X21C0, 0X2080, 0XE041,
        0XA001, 0X60C0, 0X6180, 0XA141, 0X6300, 0XA3C1, 0XA281, 0X6240,
        0X6600, 0XA6C1, 0XA781, 0X6740, 0XA501, 0X65C0, 0X6480, 0XA441,
        0X6C00, 0XACC1, 0XAD81, 0X6D40, 0XAF01, 0X6FC0, 0X6E80, 0XAE41,
        0XAA01, 0X6AC0, 0X6B80, 0XAB41, 0X6900, 0XA9C1, 0XA881, 0X6840,
        0X7800, 0XB8C1, 0XB981, 0X7940, 0XBB01, 0X7BC0, 0X7A80, 0XBA41,
        0XBE01, 0X7EC0, 0X7F80, 0XBF41, 0X7D00, 0XBDC1, 0XBC81, 0X7C40,
        0XB401, 0X74C0, 0X7580, 0XB541, 0X7700, 0XB7C1, 0XB681, 0X7640,
        0X7200, 0XB2C1, 0XB381, 0X7340, 0XB101, 0X71C0, 0X7080, 0XB041,
        0X5000, 0X90C1, 0X9181, 0X5140, 0X9301, 0X53C0, 0X5280, 0X9241,
        0X9601, 0X56C0, 0X5780, 0X9741, 0X5500, 0X95C1, 0X9481, 0X5440,
        0X9C01, 0X5CC0, 0X5D80, 0X9D41, 0X5F00, 0X9FC1, 0X9E81, 0X5E40,
        0X5A00, 0X9AC1, 0X9B81, 0X5B40, 0X9901, 0X59C0, 0X5880, 0X9841,
        0X8801, 0X48C0, 0X4980, 0X8941, 0X4B00, 0X8BC1, 0X8A81, 0X4A40,
        0X4E00, 0X8EC1, 0X8F81, 0X4F40, 0X8D01, 0X4DC0, 0X4C80, 0X8C41,
        0X4400, 0X84C1, 0X8581, 0X4540, 0X8701, 0X47C0, 0X4680, 0X8641,
        0X8201, 0X42C0, 0X4380, 0X8341, 0X4100, 0X81C1, 0X8081, 0X4040
    };

    uint8_t nTemp;
    uint16_t wCRCWord = 0xFFFF;

   while (wLength--)
   {
      nTemp = *nData++ ^ wCRCWord;
      wCRCWord >>= 8;
      wCRCWord ^= wCRCTable[nTemp];
   }
   return wCRCWord;
}

static void on_sent(struct bt_conn *conn, void *user_data)
{
	k_event_post(&events, EVT_SENT);
}

/* Write without response, and wait until it has actually gone out. */
static int write_cmd(uint16_t handle, const uint8_t *data, uint16_t len)
{
	int err;

	k_event_clear(&events, EVT_SENT);
	err = bt_gatt_write_without_response_cb(default_conn, handle, data, len, false, on_sent,
						NULL);
	if (err) {
		printk("Write to 0x%02x failed (err %d)\n", handle, err);
		return err;
	}
	if (!wait_for(EVT_SENT, K_SECONDS(2))) {
		printk("Write to 0x%02x not sent\n", handle);
		return -ETIMEDOUT;
	}
	return 0;
}

/* Only in the debug build with the full log (debug-no-mcuboot.conf): the raw bytes. */
static void dump(const char *what, const uint8_t *data, size_t len)
{
	char hex[3 * 32 + 1] = "";

	if (!IS_ENABLED(CONFIG_LOG)) {
		return;
	}
	for (size_t i = 0; i < len && i < 32; i++) {
		snprintk(hex + 3 * i, 4, " %02x", data[i]);
	}
	printk("%s%s\n", what, hex);
}

static int send_command_with_checksum(const uint8_t *data, uint8_t len)
{
	/* a command is max 9 bytes, we add two more for the checksum */
	uint8_t final_data[11];
	int err;

	__ASSERT_NO_MSG(len <= 9);
	memcpy(final_data, data, len);
	sys_put_le16(CRC16(final_data, len), final_data + len);
	dump("Modbus ->", final_data, len + 2);
	err = write_cmd(HANDLE_UART_WRITE, final_data, len + 2);
	k_msleep(100);
	return err;
}

/*
 * The commands are Modbus RTU requests: unit, function, register, ... The
 * bike passes them on to the unit (1 is the motor controller, 10 the bike's
 * own controller), and sends the answers back as UART notifications, which
 * notify_func() cuts into frames for us. As in web/bike.js.
 */
#define MOTOR 1
#define BIKE  10

#define REG_BIKE_SPEED_LIMIT  4   /* on BIKE, in km/h */
#define REG_SPEED_MODE        11  /* 1 torque, 2 torque with speed limiting */
#define REG_FIELD_WEAKENING   129
#define REG_COMMAND           511 /* 0x7fff saves the settings in flash, 0 closes */

struct modbus_frame {
	uint8_t len;
	uint8_t data[32];
};

K_MSGQ_DEFINE(answers, sizeof(struct modbus_frame), 4, 1);
static struct modbus_frame incoming;
static atomic_t answers_reset; /* start afresh: a new request went out */

/* The length of the frame in buf: 0 if we can't tell yet, -1 if it makes no sense. */
static int frame_length(const uint8_t *buf, size_t len)
{
	if (len < 2) {
		return 0;
	}
	if (buf[0] == 0xff) {
		return 2; /* the bike itself: the unit isn't there (the bike is off) */
	}
	if (buf[1] & 0x80) {
		return 5; /* exception: unit, function, code, CRC */
	}
	if (buf[1] == 3 || buf[1] == 4) {
		return len < 3 ? 0 : 5 + buf[2]; /* unit, function, byte count, data, CRC */
	}
	if (buf[1] == 6 || buf[1] == 16) {
		return 8; /* unit, function, register, value or count, CRC */
	}
	return -1;
}

/* Runs in the Bluetooth thread, with each notification from the bike's UART. */
static void take_answer_bytes(const uint8_t *data, uint16_t length)
{
	dump("Modbus <-", data, length);
	if (atomic_clear(&answers_reset)) {
		incoming.len = 0;
	}
	for (uint16_t i = 0; i < length; i++) {
		int want;

		incoming.data[incoming.len++] = data[i];
		want = frame_length(incoming.data, incoming.len);
		if (want < 0 || want > sizeof(incoming.data)) {
			incoming.len = 0;
		} else if (want > 0 && incoming.len == want) {
			/* Like web/bike.js, don't insist on the checksum. */
			k_msgq_put(&answers, &incoming, K_NO_WAIT);
			incoming.len = 0;
		}
	}
}

/* Send a request (without checksum), and wait for that unit's answer to it. */
static int modbus(const uint8_t *request, uint8_t len, struct modbus_frame *answer, int timeout_ms)
{
	int64_t until;
	int err;

	atomic_set(&answers_reset, 1);
	k_msgq_purge(&answers);
	err = send_command_with_checksum(request, len);
	if (err) {
		return err;
	}
	until = k_uptime_get() + timeout_ms;
	for (;;) {
		int64_t left = until - k_uptime_get();

		if (left <= 0 || k_msgq_get(&answers, answer, K_MSEC(left)) != 0) {
			printk("No answer from unit %u to function %u\n", request[0], request[1]);
			return -ETIMEDOUT;
		}
		if (answer->data[0] == 0xff) {
			return -EHOSTDOWN; /* the bike couldn't pass it on */
		}
		if (answer->data[0] == request[0] && (answer->data[1] & 0x7f) == request[1]) {
			return (answer->data[1] & 0x80) ? -EPROTO : 0;
		}
	}
}

static int read_register(uint8_t unit, uint16_t reg, uint16_t *value)
{
	const uint8_t request[] = {unit, 3, reg >> 8, reg & 0xff, 0, 1};
	struct modbus_frame answer;
	int err;

	err = modbus(request, sizeof(request), &answer, 1500);
	if (err) {
		return err;
	}
	if (answer.len < 7 || answer.data[2] != 2) {
		return -EPROTO;
	}
	*value = sys_get_be16(answer.data + 3);
	return 0;
}

static int check_register(uint8_t unit, uint16_t reg, uint16_t want)
{
	uint16_t got;
	int err = read_register(unit, reg, &got);

	if (!err && got != want) {
		printk("Register %u of unit %u reads %u, not %u\n", reg, unit, got, want);
		err = -EIO;
	}
	return err;
}

static uint8_t read_func(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params,
			 const void *data, uint16_t length)
{
	read_err = err;
	if (data) {
		read_len = MIN(length, sizeof(read_data));
		memcpy(read_data, data, read_len);
	}
	k_event_post(&events, EVT_READ);
	return BT_GATT_ITER_STOP;
}

static const uint8_t power_on = 1;
static const uint8_t power_off = 0;

/* Read whether the bike is on. */
static int read_power(bool *is_on)
{
	int err;

	read_params.func = read_func;
	read_params.handle_count = 1;
	read_params.single.handle = HANDLE_ON_OFF;
	read_params.single.offset = 0;
	read_err = 0;
	read_len = 0;
	k_event_clear(&events, EVT_READ);

	err = bt_gatt_read(default_conn, &read_params);
	if (err) {
		printk("Reading the on/off state failed (err %d)\n", err);
		return err;
	}
	if (!wait_for(EVT_READ, K_SECONDS(2))) {
		printk("No answer about the on/off state\n");
		return -ETIMEDOUT;
	}
	if (read_err || read_len < 1) {
		printk("Couldn't read the on/off state (ATT err 0x%02x, %u bytes)\n", read_err,
		       read_len);
		return -EIO;
	}

	/*
	 * 0x01 is on. Off reads 0x00 at first and 0x03 a little later (it
	 * looks like a deeper sleep), so anything but 0x01 counts as off.
	 */
	*is_on = read_data[0] == 0x01;
	printk("on/off state: %u byte(s), first 0x%02x\n", read_len, read_data[0]);
	return 0;
}

/* Read whether the bike is on, and write the opposite. */
static int bike_toggle_power(void)
{
	bool is_on;
	int err = read_power(&is_on);

	if (err) {
		return err;
	}
	printk("Turning the bike %s\n", is_on ? "off" : "on");
	err = write_cmd(HANDLE_ON_OFF, is_on ? &power_off : &power_on, 1);
	if (!err) {
		printk("Sent at %u ms\n", k_uptime_get_32());
	}
	return err;
}

/*
 * The motor controller only answers while the bike is on: switch it on if
 * it's off (and leave it on), and wait until the motor controller answers.
 */
static int switch_bike_on(void)
{
	int64_t until;
	uint16_t mode;
	bool is_on;
	int err = read_power(&is_on);

	if (err) {
		return err;
	}
	if (!is_on) {
		printk("Switching the bike on first\n");
		err = write_cmd(HANDLE_ON_OFF, &power_on, 1);
		if (err) {
			return err;
		}
	}
	until = k_uptime_get() + MOTOR_START_MS;
	for (;;) {
		err = read_register(MOTOR, REG_SPEED_MODE, &mode);
		if (!err) {
			printk("Motor controller answers at %u ms\n", k_uptime_get_32());
			return 0;
		}
		if (k_uptime_get() >= until) {
			printk("The motor controller didn't answer (err %d)\n", err);
			return err;
		}
		k_msleep(500);
	}
}

static void subscribe(void);

/*
 * Store the motor controller's settings in its flash, the way web/bike.js
 * does. It confirms each write to its command register. (Its "flash
 * parameter cycle counter", register 432, doesn't go up with every save, so
 * it can't tell us more. Settings saved this way do survive switching off.)
 */
static int save_command(const uint8_t *request, int timeout_ms)
{
	struct modbus_frame answer;
	int err = modbus(request, 9, &answer, timeout_ms);

	if (!err && (answer.len < 8 || sys_get_be16(answer.data + 2) != REG_COMMAND)) {
		err = -EPROTO;
	}
	return err;
}

static int persist_motor_settings(void)
{
	int err;

	k_msleep(300);
	err = save_command(write_flash, 3000);
	if (!err) {
		k_msleep(300);
		err = save_command(close_flash, 1000);
	}
	if (err) {
		printk("Motor settings not saved (err %d)\n", err);
	} else {
		printk("Motor settings saved\n");
	}
	return err;
}

/*
 * Field weakening: motor controller register 129, the maximum field weakening
 * current as a share of the motor's rated current, where 4096 is 100 %
 * (15 % is 614). 0 = none.
 */
#define FIELD_WEAKENING (CONFIG_COWBOY_FIELD_WEAKENING * 4096 / 100)

static const uint8_t no_field_weakening[] = {0x01, 0x10, 0x00, 0x81, 0x00, 0x01, 0x02, 0x00, 0x00};
static const uint8_t field_weakening[] = {0x01, 0x10, 0x00, 0x81, 0x00, 0x01, 0x02,
					  FIELD_WEAKENING >> 8, FIELD_WEAKENING & 0xff};

static int set_bike_speed_limit(uint8_t speed_limit)
{
	int err;

	if (speed_limit < 20 || speed_limit > 40) {
		printk("not setting speed limit, has to be a good number, not %u\n", speed_limit);
		return -EINVAL;
	}
	printk("setting speed to %u\n", speed_limit);
	subscribe();
	err = switch_bike_on();
	if (err) {
		return err;
	}
	const uint8_t d1[] = {10, 16, 0, 4, 0, 1, 2, 0, speed_limit};
	err = send_command_with_checksum(d1, 9);
	if (err) {
		return err;
	}

	k_msleep(300);
	/* set motor to torque mode + speed limit */
	static const uint8_t d2[] = {1, 16, 0, 11, 0, 1, 2, 0, 2};
	err = send_command_with_checksum(d2, 9);
	if (err) {
		return err;
	}

	k_msleep(300);
	err = send_command_with_checksum(no_field_weakening, 9);
	if (err) {
		return err;
	}

	/* Only save what arrived. */
	k_msleep(300);
	err = check_register(BIKE, REG_BIKE_SPEED_LIMIT, speed_limit);
	if (!err) {
		err = check_register(MOTOR, REG_SPEED_MODE, 2);
	}
	if (!err) {
		err = check_register(MOTOR, REG_FIELD_WEAKENING, 0);
	}
	if (err) {
		return err;
	}
	return persist_motor_settings();
}

/*
 * Pure torque mode: the motor assists without a speed limit. Field weakening
 * (CONFIG_COWBOY_FIELD_WEAKENING, 15 % as in 2022) raises its top speed.
 */
static int remove_bike_speed_limit(void)
{
	static const uint8_t pure_torque_mode[] = {1, 16, 0, 11, 0, 1, 2, 0, 1};
	int err;

	printk("removing the speed limit, field weakening %d%%\n", CONFIG_COWBOY_FIELD_WEAKENING);
	subscribe();
	err = switch_bike_on();
	if (err) {
		return err;
	}
	err = send_command_with_checksum(pure_torque_mode, 9);
	if (err) {
		return err;
	}

	k_msleep(300);
	err = send_command_with_checksum(field_weakening, 9);
	if (err) {
		return err;
	}

	/* Only save what arrived. */
	k_msleep(300);
	err = check_register(MOTOR, REG_SPEED_MODE, 1);
	if (!err) {
		err = check_register(MOTOR, REG_FIELD_WEAKENING, FIELD_WEAKENING);
	}
	if (err) {
		return err;
	}
	return persist_motor_settings();
}

static uint8_t notify_func(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			   const void *data, uint16_t length)
{
	if (!data) {
		printk("Unsubscribed\n");
		params->value_handle = 0;
		return BT_GATT_ITER_STOP;
	}
	take_answer_bytes(data, length);
	return BT_GATT_ITER_CONTINUE;
}

static void subscribe_func(struct bt_conn *conn, uint8_t err,
			   struct bt_gatt_subscribe_params *params)
{
	if (err) {
		printk("Subscribe failed (ATT err 0x%02x), carrying on\n", err);
	}
	k_event_post(&events, EVT_SUBSCRIBED);
}

/*
 * The bike only listens to UART commands while we're subscribed to its
 * notifications. Switching it on or off doesn't need this.
 */
static void subscribe(void)
{
	int err;

	subscribe_params.ccc_handle = HANDLE_UART_CCC;
	subscribe_params.value_handle = HANDLE_UART_NOTIFY;
	subscribe_params.value = BT_GATT_CCC_NOTIFY;
	subscribe_params.notify = notify_func;
	subscribe_params.subscribe = subscribe_func;

	err = bt_gatt_subscribe(default_conn, &subscribe_params);
	if (err) {
		printk("Subscribe failed (err %d), carrying on\n", err);
		return;
	}
	wait_for(EVT_SUBSCRIBED, K_SECONDS(1));
	k_msleep(100);
}

/*
 * We're central towards the bike. In setup mode the web page connects to us
 * as well, and there we're peripheral.
 */
static bool is_bike(struct bt_conn *conn)
{
	struct bt_conn_info info;

	return bt_conn_get_info(conn, &info) == 0 && info.role == BT_CONN_ROLE_CENTRAL;
}

static void connected(struct bt_conn *conn, uint8_t conn_err)
{
	if (!is_bike(conn)) {
		if (!conn_err) {
			printk("Browser connected\n");
			atomic_set(&browser_connected, 1);
			k_event_post(&setup_events, SETUP_EVT_CONNECTED);
		}
		return;
	}
	if (conn_err) {
		printk("Failed to connect (err 0x%02x)\n", conn_err);
		last_disconnect_reason = conn_err;
		k_event_post(&events, EVT_FAILED | EVT_DISCONNECTED);
		return;
	}
	printk("Connected at %u ms\n", k_uptime_get_32());
	k_event_post(&events, EVT_CONNECTED);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (!is_bike(conn)) {
		printk("Browser disconnected (reason 0x%02x)\n", reason);
		atomic_set(&browser_connected, 0);
		k_event_post(&setup_events, SETUP_EVT_DISCONNECTED);
		return;
	}
	printk("Disconnected (reason 0x%02x)\n", reason);
	last_disconnect_reason = reason;
	k_event_post(&events, EVT_DISCONNECTED);
}

static void security_changed(struct bt_conn *conn, bt_security_t level,
			     enum bt_security_err err)
{
	if (!is_bike(conn)) {
		return;
	}
	if (err) {
		printk("Security failed (err %d)\n", err);
		pairing_error = err;
		k_event_post(&events, EVT_FAILED | EVT_PAIRING_FAILED);
		return;
	}
	printk("Paired at %u ms (security level %u)\n", k_uptime_get_32(), level);
	if (level >= BT_SECURITY_L2) {
		k_event_post(&events, EVT_SECURED);
	}
}

static void le_param_updated(struct bt_conn *conn, uint16_t interval, uint16_t latency,
			     uint16_t timeout)
{
	printk("%s connection interval now %u.%02u ms, latency %u\n",
	       is_bike(conn) ? "Bike" : "Browser", interval * 125 / 100, interval * 125 % 100,
	       latency);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.security_changed = security_changed,
	.le_param_updated = le_param_updated,
};

static void passkey_entry(struct bt_conn *conn)
{
	if (!is_bike(conn)) {
		/* The browser wants to pair with us. Not needed, so no. */
		printk("Not pairing with the browser\n");
		bt_conn_auth_cancel(conn);
		return;
	}
	printk("passkey requested, sending it\n");
	bt_conn_auth_passkey_entry(conn, passkey_to_enter);
}

static void cancel(struct bt_conn *conn)
{
	printk("pairing cancel\n");
}

static void pairing_failed(struct bt_conn *conn, enum bt_security_err reason)
{
	if (!is_bike(conn)) {
		return;
	}
	printk("pairing failed (reason %d)\n", reason);
	pairing_error = reason;
	k_event_post(&events, EVT_FAILED | EVT_PAIRING_FAILED);
}

static struct bt_conn_auth_cb conn_auth_callbacks = {
	.passkey_entry = passkey_entry,
	.cancel = cancel,
};

static struct bt_conn_auth_info_cb conn_auth_info_callbacks = {
	.pairing_failed = pairing_failed,
};

static int bluetooth_init(void)
{
	static bool ready;
	int err;

	if (ready) {
		return 0;
	}
	err = bt_enable(NULL);
	if (err) {
		printk("Bluetooth init failed (err %d)\n", err);
		return err;
	}
	bt_set_bondable(false);
	bt_conn_auth_cb_register(&conn_auth_callbacks);
	bt_conn_auth_info_cb_register(&conn_auth_info_callbacks);
	ready = true;
	return 0;
}

/* Disconnect from the bike, if we're connected. */
static void disconnect_bike(void)
{
	if (!default_conn) {
		return;
	}
	bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	k_event_wait(&events, EVT_DISCONNECTED, false, K_SECONDS(1));
	bt_conn_unref(default_conn);
	default_conn = NULL;
}

/*
 * Connect to the bike and pair, with passkey_to_enter. Now and then the radio
 * link drops right after connecting (0x3e, "failed to be established"), e.g.
 * just after the bike switched off, so that is retried. A timeout or a pairing
 * error isn't. Returns -EACCES if the bike refused to pair.
 */
static int connect_and_pair(const bt_addr_le_t *address, const struct bt_le_conn_param *param)
{
	int err;

	for (int attempt = 1; attempt <= 3; attempt++) {
		k_event_clear(&events, UINT32_MAX);
		last_disconnect_reason = 0;

		err = bt_conn_le_create(address, BT_CONN_LE_CREATE_CONN, param, &default_conn);
		if (err) {
			printk("Create conn failed (err %d)\n", err);
			return err;
		}

		if (wait_for(EVT_CONNECTED, K_SECONDS(5))) {
			/*
			 * The bike only does legacy pairing. We still enter
			 * its passkey (Zephyr keeps asking for MITM), but
			 * Zephyr no longer counts a legacy passkey as
			 * authenticated, so level 2 is the most we can get.
			 */
			err = bt_conn_set_security(default_conn, BT_SECURITY_L2);
			if (!err && wait_for(EVT_SECURED, K_SECONDS(5))) {
				return 0;
			}
		}

		/* Make sure the link is down, then look at why it went. */
		disconnect_bike();

		if (k_event_test(&events, EVT_PAIRING_FAILED)) {
			return -EACCES;
		}
		if (last_disconnect_reason != BT_HCI_ERR_CONN_FAIL_TO_ESTAB) {
			return -EIO;
		}
		printk("Link didn't come up (0x%02x), trying again\n", last_disconnect_reason);
		/* the stack lets go of the old connection just after the callback */
		k_msleep(200);
	}
	return -ETIMEDOUT;
}

static int connect_to_bike(void)
{
	int err = bluetooth_init();

	if (err) {
		return err;
	}
	passkey_to_enter = bike.passkey;
	err = connect_and_pair(&bike.address, FAST_CONN_PARAM);
	if (err) {
		printk("Couldn't connect and pair (err %d)\n", err);
	}
	return err;
}

/*
 * After an update, MCUboot runs the new firmware on trial: unless it's
 * confirmed, the next reset (the next press) puts the old firmware back. So
 * a new firmware starts in setup mode, and is confirmed once it has shown it
 * works: when the setup page connects to it, or when it has connected to the
 * bike and paired.
 */
static bool on_trial(void)
{
#if defined(CONFIG_BOOTLOADER_MCUBOOT)
	return mcuboot_swap_type() == BOOT_SWAP_TYPE_REVERT;
#else
	return false;
#endif
}

static void confirm_firmware(void)
{
#if defined(CONFIG_BOOTLOADER_MCUBOOT)
	if (!boot_is_img_confirmed()) {
		int err = boot_write_img_confirmed();

		printk("Firmware %s confirmed (err %d)\n", APP_VERSION_STRING, err);
	}
#endif
}

/* The bike thread: connect while the press is timed, then act on it. */
static void bike_main(void *p1, void *p2, void *p3)
{
	int err = connect_to_bike();

	k_sem_take(&gesture_known, K_FOREVER);
	if (!err) {
		switch (gesture) {
		case GESTURE_SHORT:
			err = bike_toggle_power();
			break;
		case GESTURE_LONG:
			err = set_bike_speed_limit(CONFIG_COWBOY_SPEED_LIMIT);
			break;
		case GESTURE_VERY_LONG:
			err = remove_bike_speed_limit();
			break;
		default:
			break;
		}
	}
	bike_result = err;
	if (!err) {
		confirm_firmware();
	}
	k_sem_give(&bike_done);

	/* The LED shows the result meanwhile. */
	disconnect_bike();
	k_sem_give(&bike_idle);
}

/*
 * Wait for the bike thread. Blink green now and then to show we're busy, and
 * count presses meanwhile (if `presses`).
 */
static int wait_for_bike(bool busy_blink, struct press_counter *presses)
{
	int64_t start = k_uptime_get();

	while (k_sem_take(&bike_done, K_MSEC(10)) != 0) {
		int64_t waited = k_uptime_get() - start;

		if (waited > BIKE_TIMEOUT_MS) {
			printk("Gave up waiting for the bike\n");
			return -ETIMEDOUT;
		}
		if (presses) {
			count_presses(presses);
		}
		if (setup_requested(presses)) {
			show_setup_requested();
		} else if (busy_blink) {
			/* 30 ms every 450 ms */
			gpio_pin_set_dt(&green_led, waited % 450 >= 420);
		}
	}
	if (busy_blink && !setup_requested(presses)) {
		gpio_pin_set_dt(&green_led, 0);
	}
	bike_finished = true;
	return bike_result;
}

/*
 * Setup mode: the web page in web-key-programming/ connects to this service.
 * Numbers are little-endian. An address is a type byte (0 public, 1 random)
 * and then 6 bytes, the last byte of "AA:BB:CC:DD:EE:FF" first.
 *
 * Info (read): protocol version (1), whether a bike is set up (0 or 1), the
 * ATT MTU of this connection (u16) and the largest SMP packet the update
 * service takes (u16), then FIRMWARE_ID as text.
 *
 * Control (write):
 *   01 [all]                       search for bikes for 15 s. With all = 1,
 *                                  report every device, not only Cowboys
 *   02                             stop searching
 *   03 <address> <passkey u32>     pair with this bike, and keep it and the
 *                                  passkey if that works
 *   04                             forget the bike
 *
 * Events (notify):
 *   01 <address> <rssi i8> <name>  found one (name cut to 11 bytes)
 *   02                             search over
 *   03 <result> <detail>           result of 03: 0 saved (setup mode ends),
 *                                  1 couldn't connect (detail: HCI reason),
 *                                  2 the bike refused (detail: SMP error, 1 is
 *                                  a wrong passkey), 3 couldn't save
 *   04                             bike forgotten
 *
 * Firmware updates go through MCUmgr's SMP service, next to this one: the
 * page uploads the image, marks it for a test, and resets the remote. MCUboot
 * then swaps it in, and the new firmware starts in setup mode on trial (see
 * on_trial()). The page checks that an update contains "cowboy-remote <board> "
 * before sending it, so a DK image doesn't end up on the round board.
 */
#define SETUP_PROTOCOL_VERSION 1

#define FIRMWARE_ID "cowboy-remote " CONFIG_BOARD_TARGET " " APP_VERSION_STRING

#define SETUP_UUID(n) BT_UUID_128_ENCODE(0xeb05df70 + (n), 0xe054, 0x44b6, 0xa0d6, 0x2e4a1b4079cc)

static const struct bt_uuid_128 setup_service_uuid = BT_UUID_INIT_128(SETUP_UUID(0));
static const struct bt_uuid_128 setup_info_uuid = BT_UUID_INIT_128(SETUP_UUID(1));
static const struct bt_uuid_128 setup_control_uuid = BT_UUID_INIT_128(SETUP_UUID(2));
static const struct bt_uuid_128 setup_events_uuid = BT_UUID_INIT_128(SETUP_UUID(3));

enum {
	CMD_SEARCH = 0x01,
	CMD_STOP_SEARCH = 0x02,
	CMD_PAIR = 0x03,
	CMD_FORGET = 0x04,
};

enum {
	EVENT_FOUND = 0x01,
	EVENT_SEARCH_OVER = 0x02,
	EVENT_PAIR_RESULT = 0x03,
	EVENT_FORGOTTEN = 0x04,
};

enum {
	PAIR_SAVED = 0,
	PAIR_NO_CONNECTION = 1,
	PAIR_REFUSED = 2,
	PAIR_NOT_SAVED = 3,
};

#define CMD_PAIR_LEN 12
#define NAME_IN_EVENT 11

struct setup_command {
	uint8_t len;
	uint8_t data[CMD_PAIR_LEN];
};

K_MSGQ_DEFINE(setup_commands, sizeof(struct setup_command), 4, 1);

static ssize_t read_info(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			 uint16_t len, uint16_t offset)
{
	uint8_t info[6 + sizeof(FIRMWARE_ID) - 1] = {SETUP_PROTOCOL_VERSION, have_bike};

	sys_put_le16(bt_gatt_get_mtu(conn), info + 2);
	sys_put_le16(IS_ENABLED(CONFIG_MCUMGR_TRANSPORT_BT) ? CONFIG_MCUMGR_TRANSPORT_NETBUF_SIZE : 0,
		     info + 4);
	memcpy(info + 6, FIRMWARE_ID, sizeof(FIRMWARE_ID) - 1);
	return bt_gatt_attr_read(conn, attr, buf, len, offset, info, sizeof(info));
}

/* Runs in the Bluetooth thread: check the command, and leave it to setup_mode(). */
static ssize_t write_control(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	const uint8_t *data = buf;
	struct setup_command command = {.len = len};
	bool ok;

	if (offset != 0 || len == 0 || len > sizeof(command.data)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	switch (data[0]) {
	case CMD_SEARCH:
		ok = len <= 2;
		break;
	case CMD_PAIR:
		ok = len == CMD_PAIR_LEN && data[1] <= BT_ADDR_LE_RANDOM &&
		     sys_get_le32(data + 8) <= 999999;
		break;
	case CMD_STOP_SEARCH:
	case CMD_FORGET:
		ok = len == 1;
		break;
	default:
		ok = false;
	}
	if (!ok) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
	memcpy(command.data, data, len);
	if (k_msgq_put(&setup_commands, &command, K_NO_WAIT)) {
		return BT_GATT_ERR(BT_ATT_ERR_PROCEDURE_IN_PROGRESS);
	}
	return len;
}

BT_GATT_SERVICE_DEFINE(setup_service,
	BT_GATT_PRIMARY_SERVICE(&setup_service_uuid.uuid),
	BT_GATT_CHARACTERISTIC(&setup_info_uuid.uuid, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       read_info, NULL, NULL),
	BT_GATT_CHARACTERISTIC(&setup_control_uuid.uuid, BT_GATT_CHRC_WRITE, BT_GATT_PERM_WRITE,
			       NULL, write_control, NULL),
	BT_GATT_CHARACTERISTIC(&setup_events_uuid.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE,
			       NULL, NULL, NULL),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* setup_service.attrs[]: the events characteristic's value */
#define EVENTS_ATTR 6

static void send_event(const uint8_t *data, uint16_t len)
{
	int err = bt_gatt_notify(NULL, &setup_service.attrs[EVENTS_ATTR], data, len);

	if (err && err != -ENOTCONN) {
		printk("Couldn't tell the browser (err %d)\n", err);
	}
}

static const struct bt_data setup_ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, SETUP_UUID(0)),
};

static const struct bt_data setup_sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

/*
 * Searching for bikes. The scan callback runs in the Bluetooth thread: it
 * hands what it finds to setup_mode() through found_devices.
 */
struct found_device {
	bt_addr_le_t address;
	int8_t rssi;
	uint8_t name_len;
	char name[NAME_IN_EVENT];
};

K_MSGQ_DEFINE(found_devices, sizeof(struct found_device), 8, 1);

#define MAX_REPORTED 24

static bool searching;
static bool search_everything;
static bt_addr_le_t reported[MAX_REPORTED];
static bool reported_name[MAX_REPORTED];
static int reported_count;

/* The bike's own services are c0b0xxxx-18eb-499d-b266-2f2910744274. */
static const uint8_t cowboy_uuid[] = {BT_UUID_128_ENCODE(0, 0x18eb, 0x499d, 0xb266, 0x2f2910744274)};
#define COWBOY_UUID_COMMON 12 /* bytes, not counting the first part */

struct advertised {
	char name[29];
	uint8_t name_len;
	bool cowboy_uuid;
};

static bool parse_advertised(struct bt_data *data, void *user_data)
{
	struct advertised *seen = user_data;

	switch (data->type) {
	case BT_DATA_NAME_COMPLETE:
	case BT_DATA_NAME_SHORTENED:
		seen->name_len = MIN(data->data_len, sizeof(seen->name));
		memcpy(seen->name, data->data, seen->name_len);
		break;
	case BT_DATA_UUID128_ALL:
	case BT_DATA_UUID128_SOME:
		for (int i = 0; i + 16 <= data->data_len; i += 16) {
			if (memcmp(data->data + i, cowboy_uuid, COWBOY_UUID_COMMON) == 0) {
				seen->cowboy_uuid = true;
			}
		}
		break;
	default:
		break;
	}
	return true;
}

/* Whether "cowboy" is in the name, in any case. */
static bool says_cowboy(const char *name, size_t len)
{
	static const char word[] = "cowboy";
	const size_t word_len = sizeof(word) - 1;

	for (size_t i = 0; i + word_len <= len; i++) {
		size_t j = 0;

		while (j < word_len && (name[i + j] | 0x20) == word[j]) {
			j++;
		}
		if (j == word_len) {
			return true;
		}
	}
	return false;
}

static void device_found(const bt_addr_le_t *address, int8_t rssi, uint8_t adv_type,
			 struct net_buf_simple *ad)
{
	struct advertised seen = {0};
	struct found_device found = {.address = *address, .rssi = rssi};
	int i;

	bt_data_parse(ad, parse_advertised, &seen);
	if (!search_everything && !seen.cowboy_uuid && !says_cowboy(seen.name, seen.name_len)) {
		return;
	}

	/* Report each device once, or twice if its name only came later. */
	for (i = 0; i < reported_count; i++) {
		if (bt_addr_le_eq(&reported[i], address)) {
			break;
		}
	}
	if (i < reported_count && (reported_name[i] || seen.name_len == 0)) {
		return;
	}
	if (i == reported_count) {
		if (reported_count == MAX_REPORTED) {
			return;
		}
		reported[reported_count++] = *address;
	}
	reported_name[i] = seen.name_len > 0;

	found.name_len = MIN(seen.name_len, sizeof(found.name));
	memcpy(found.name, seen.name, found.name_len);
	k_msgq_put(&found_devices, &found, K_NO_WAIT);
}

static void stop_search(void)
{
	if (searching) {
		bt_le_scan_stop();
		searching = false;
	}
}

static int start_search(bool everything)
{
	int err;

	stop_search();
	search_everything = everything;
	reported_count = 0;
	k_msgq_purge(&found_devices);

	/* Active, for the names in scan responses. */
	err = bt_le_scan_start(BT_LE_SCAN_PARAM(BT_LE_SCAN_TYPE_ACTIVE, BT_LE_SCAN_OPT_NONE,
						BT_GAP_SCAN_FAST_INTERVAL,
						BT_GAP_SCAN_FAST_WINDOW),
			       device_found);
	if (err) {
		printk("Couldn't search (err %d)\n", err);
		return err;
	}
	printk("Searching for %s\n", everything ? "every device" : "bikes");
	searching = true;
	return 0;
}

static void report_found(const struct found_device *found)
{
	uint8_t event[1 + sizeof(bt_addr_le_t) + 1 + NAME_IN_EVENT] = {EVENT_FOUND};

	if (IS_ENABLED(CONFIG_PRINTK)) {
		char address[BT_ADDR_LE_STR_LEN];

		bt_addr_le_to_str(&found->address, address, sizeof(address));
		printk("Found %s, %d dBm, \"%.*s\"\n", address, found->rssi, found->name_len,
		       found->name);
	}

	event[1] = found->address.type;
	memcpy(event + 2, found->address.a.val, sizeof(found->address.a.val));
	event[8] = (uint8_t)found->rssi;
	memcpy(event + 9, found->name, found->name_len);
	send_event(event, 9 + found->name_len);
}

/* Try the bike and passkey from the page. Keep them if pairing works. */
static bool pair_and_save(const uint8_t *data)
{
	struct bike_config candidate = {.version = BIKE_CONFIG_VERSION};
	uint8_t result[] = {EVENT_PAIR_RESULT, PAIR_SAVED, 0};
	int err;

	candidate.address.type = data[0];
	memcpy(candidate.address.a.val, data + 1, sizeof(candidate.address.a.val));
	candidate.passkey = sys_get_le32(data + 7);

	printk("Trying to pair with the bike\n");
	passkey_to_enter = candidate.passkey;
	err = connect_and_pair(&candidate.address, BT_LE_CONN_PARAM_DEFAULT);
	disconnect_bike();
	if (err == -EACCES) {
		result[1] = PAIR_REFUSED;
		result[2] = pairing_error;
	} else if (err) {
		result[1] = PAIR_NO_CONNECTION;
		result[2] = last_disconnect_reason;
	} else {
		err = settings_save_one("remote/bike", &candidate, sizeof(candidate));
		if (err) {
			printk("Couldn't save the bike (err %d)\n", err);
			result[1] = PAIR_NOT_SAVED;
			result[2] = (uint8_t)-err;
		} else {
			bike = candidate;
			have_bike = true;
		}
	}
	printk("Pairing result %u (%u)\n", result[1], result[2]);
	send_event(result, sizeof(result));

	gpio_pin_set_dt(&green_led, 0);
	if (result[1] != PAIR_SAVED) {
		gpio_pin_set_dt(&red_led, 1);
		k_msleep(2000);
		gpio_pin_set_dt(&red_led, 0);
		gpio_pin_set_dt(&green_led, 1);
		return false;
	}
	blink(&green_led, 3, 150, 150);
	return true;
}

static void forget_bike(void)
{
	int err = settings_delete("remote/bike");

	printk("Forgetting the bike (err %d)\n", err);
	have_bike = false;
	send_event((const uint8_t[]){EVENT_FORGOTTEN}, 1);
}

static void disconnect_browser(struct bt_conn *conn, void *user_data)
{
	if (!is_bike(conn)) {
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

#if defined(CONFIG_MCUMGR_GRP_IMG_STATUS_HOOKS)
/* Each piece of a firmware update counts as activity, for the idle timeout. */
static enum mgmt_cb_return update_chunk(uint32_t event, enum mgmt_cb_return prev_status,
					int32_t *rc, uint16_t *group, bool *abort_more, void *data,
					size_t data_size)
{
	k_event_post(&setup_events, SETUP_EVT_UPLOADING);
	return MGMT_CB_OK;
}

static struct mgmt_callback update_callback = {
	.callback = update_chunk,
	.event_id = MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK,
};
#endif

static void setup_mode(void)
{
	struct press_counter press = {.down = button_pressed(), .changed = k_uptime_get()};
	int64_t idle_until = k_uptime_get() + SETUP_IDLE_MS;
	int64_t search_until = 0;
	bool advertising = false;
	bool saved = false;
	struct setup_command command;
	struct found_device found;
	int64_t upload_seen = 0;
	int err;

	printk("Setup mode%s\n", have_bike ? "" : " (no bike yet)");
	show_setup_requested();
	if (bluetooth_init()) {
		return;
	}
	k_event_clear(&setup_events, UINT32_MAX);
	k_msgq_purge(&setup_commands);
#if defined(CONFIG_MCUMGR_GRP_IMG_STATUS_HOOKS)
	static bool hooked;

	if (!hooked) {
		mgmt_callback_register(&update_callback);
		hooked = true;
	}
#endif

	/* A press ends it (once the one that started it is over). */
	while (!saved && press.count == 0 && k_uptime_get() < idle_until) {
		uint32_t happened = k_event_clear(&setup_events, UINT32_MAX);

		if (happened) {
			idle_until = k_uptime_get() + SETUP_IDLE_MS;
		}
		if (happened & SETUP_EVT_CONNECTED) {
			advertising = false; /* connecting stops it */
			confirm_firmware();
		}
		if (happened & SETUP_EVT_UPLOADING) {
			upload_seen = k_uptime_get();
		}
		if (upload_seen) {
			/* Green blinks while an update comes in, and is steady again after. */
			bool receiving = k_uptime_get() - upload_seen < UPLOAD_QUIET_MS;

			gpio_pin_set_dt(&green_led, !receiving || (k_uptime_get() / 200) % 2);
			if (!receiving) {
				upload_seen = 0;
			}
		}
		if ((happened & SETUP_EVT_DISCONNECTED) && searching) {
			stop_search();
			search_until = 0;
		}
		if (!advertising && !atomic_get(&browser_connected)) {
			/* Can fail for a moment after a disconnect: then retry. */
			err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_2, setup_ad, ARRAY_SIZE(setup_ad),
					      setup_sd, ARRAY_SIZE(setup_sd));
			advertising = !err || err == -EALREADY;
			if (advertising) {
				printk("Advertising\n");
			}
		}

		while (k_msgq_get(&found_devices, &found, K_NO_WAIT) == 0) {
			report_found(&found);
		}
		if (search_until && k_uptime_get() > search_until) {
			stop_search();
			search_until = 0;
			send_event((const uint8_t[]){EVENT_SEARCH_OVER}, 1);
		}

		count_presses(&press);
		if (k_msgq_get(&setup_commands, &command, K_MSEC(20)) != 0) {
			continue;
		}

		idle_until = k_uptime_get() + SETUP_IDLE_MS;
		switch (command.data[0]) {
		case CMD_SEARCH:
			err = start_search(command.len > 1 && command.data[1]);
			search_until = err ? 0 : k_uptime_get() + SEARCH_MS;
			if (err) {
				send_event((const uint8_t[]){EVENT_SEARCH_OVER}, 1);
			}
			break;
		case CMD_STOP_SEARCH:
			stop_search();
			search_until = 0;
			send_event((const uint8_t[]){EVENT_SEARCH_OVER}, 1);
			break;
		case CMD_PAIR:
			stop_search();
			search_until = 0;
			saved = pair_and_save(command.data + 1);
			break;
		case CMD_FORGET:
			forget_bike();
			break;
		}
	}

	printk("Leaving setup mode (%s)\n",
	       saved ? "bike saved" : press.count ? "button pressed" : "nothing happening");
	stop_search();
	bt_le_adv_stop();
	if (atomic_get(&browser_connected)) {
		bt_conn_foreach(BT_CONN_TYPE_LE, disconnect_browser, NULL);
		k_event_wait(&setup_events, SETUP_EVT_DISCONNECTED, false, K_MSEC(500));
	}
}

/*
 * Started without a press: the battery went in, its voltage dipped too far
 * (a brownout: both leave no reset cause), or the firmware crashed and
 * restarted (CONFIG_RESET_ON_FATAL_ERROR). Show which, before the fade-out.
 */
static void show_restart(uint32_t reset_cause)
{
	if (reset_cause & (RESET_SOFTWARE | RESET_CPU_LOCKUP | RESET_WATCHDOG)) {
		printk("Restarted after a crash\n");
		blink(&red_led, 5, 80, 80);
	} else if ((reset_cause & ~RESET_POR) == 0) {
		printk("Powered up, or the battery dipped\n");
		blink(&red_led, 1, 1000, 200);
	}
}

static FUNC_NORETURN void shut_down(void)
{
	/* Let the bike thread finish disconnecting. */
	if (bike_finished) {
		k_sem_take(&bike_idle, K_MSEC(1500));
	}

	/* GPIO outputs keep their level in System OFF */
	gpio_pin_set_dt(&green_led, 0);
	gpio_pin_set_dt(&red_led, 0);

	/*
	 * Wake up on the next press. If the button is still held, wake up on
	 * its release first (and go straight back to sleep then), or it would
	 * wake us right away and look like a new press.
	 */
	if (button_pressed()) {
		nrf_power_gpregret_set(NRF_POWER, 1, WAITING_FOR_RELEASE);
		gpio_pin_interrupt_configure_dt(&button, GPIO_INT_LEVEL_INACTIVE);
		printk("Powering off until the button is released\n");
	} else {
		/* The red LED fades out: off now, until the next press. */
		fade_out();
		gpio_pin_interrupt_configure_dt(&button, GPIO_INT_LEVEL_ACTIVE);
		printk("Powering off\n");
	}

	/* Write out the deferred log, or it's lost. */
	if (IS_ENABLED(CONFIG_LOG)) {
		log_panic();
	}

	/* A stale latch bit would wake us straight back up. */
	nrf_gpio_latches_read_and_clear(0, 1, &(uint32_t){0});
	sys_poweroff();
}

/*
 * Lock the debug port, so the passkey can't be read out over SWD. On the
 * nRF52832 revision 2 that's only UICR.APPROTECT, which survives everything
 * but erasing the whole chip, and takes effect at the next reset (every
 * wake-up is one). Later revisions read the same register at boot.
 */
static void lock_debug_port(void)
{
	if (!IS_ENABLED(CONFIG_COWBOY_LOCK_DEBUG_PORT) ||
	    (NRF_UICR->APPROTECT & UICR_APPROTECT_PALL_Msk) == UICR_APPROTECT_PALL_Enabled) {
		return;
	}
	nrf_nvmc_mode_set(NRF_NVMC, NRF_NVMC_MODE_WRITE);
	NRF_UICR->APPROTECT = ~UICR_APPROTECT_PALL_Msk | UICR_APPROTECT_PALL_Enabled;
	while (!nrf_nvmc_ready_check(NRF_NVMC)) {
	}
	nrf_nvmc_mode_set(NRF_NVMC, NRF_NVMC_MODE_READONLY);
}

int main(void)
{
	uint32_t reset_cause = 0;
	struct press_counter presses;
	struct press_counter *counting = NULL;
	bool pressed;
	bool powered_up;
	int err;

	gpio_pin_configure_dt(&green_led, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&red_led, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&button, GPIO_INPUT);

	hwinfo_get_reset_cause(&reset_cause);
	hwinfo_clear_reset_cause();
	lock_debug_port();
	load_bike();
	printk("Booted %s in %u ms (reset cause 0x%x, woken by pins 0x%x%s), button %d%s\n",
	       APP_VERSION_STRING, boot_us() / 1000, reset_cause, woken_by,
	       release_wake ? ", release" : "", button_pressed(),
	       have_bike ? "" : ", no bike set up");

	if (on_trial()) {
		/* Just updated: wait for the setup page to come back. */
		setup_mode();
		shut_down();
	}

	pressed = button_pressed() || (woken_by & BIT(button.pin));
	powered_up = !(reset_cause & RESET_LOW_POWER_WAKE);

	if (release_wake) {
		shut_down();
	}
	if (!have_bike) {
		/* Nothing to do but get set up. */
		if (pressed || powered_up) {
			setup_mode();
		}
		shut_down();
	}
	if (!pressed) {
		show_restart(reset_cause);
		shut_down();
	}

	k_thread_create(&bike_thread, bike_stack, K_THREAD_STACK_SIZEOF(bike_stack), bike_main,
			NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	gesture = time_press();
	printk("Press: %s, at %u ms\n", gesture_names[gesture], k_uptime_get_32());
	k_sem_give(&gesture_known);

	if (gesture == GESTURE_CANCELLED) {
		/* let the bike thread finish so we can disconnect cleanly */
		gpio_pin_set_dt(&red_led, 0);
		wait_for_bike(false, NULL);
		shut_down();
	}

	if (gesture == GESTURE_SHORT) {
		/* It might be the first of five: count the presses after it. */
		presses = (struct press_counter){.count = 1, .last_press = k_uptime_get()};
		counting = &presses;
	}

	err = wait_for_bike(gesture != GESTURE_VERY_LONG, counting);
	gpio_pin_set_dt(&red_led, 0);
	if (setup_requested(counting)) {
		/* skip showing the result */
	} else if (err) {
		printk("Didn't work (err %d)\n", err);
		gpio_pin_set_dt(&red_led, 1);
		watch_presses(counting, 2000);
	} else if (gesture == GESTURE_LONG) {
		/* Speed limit saved in the motor controller: green, slowing down. */
		ramp(&green_led, false);
	} else if (gesture == GESTURE_VERY_LONG) {
		/* No speed limit, saved: green speeding up. */
		ramp(&green_led, true);
	} else {
		gpio_pin_set_dt(&green_led, 1);
		watch_presses(counting, 1000);
	}

	/* While presses keep coming, they might still add up to five. */
	while (counting && counting->count > 1 && !setup_requested(counting) &&
	       k_uptime_get() - counting->last_press < PRESS_GAP_MS) {
		watch_presses(counting, 10);
	}

	if (setup_requested(counting) && bike_finished) {
		k_sem_take(&bike_idle, K_MSEC(1500));
		bike_finished = false;
		setup_mode();
	}
	shut_down();
}
