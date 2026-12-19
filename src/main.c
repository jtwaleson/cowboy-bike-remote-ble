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
 *                    removed. Let go while it's blinking to cancel: nothing
 *                    is sent to the bike.
 *
 * While it's busy the green LED blinks briefly. Then:
 *
 *   green for a second           done (on/off toggled, or limit removed)
 *   three slow red flashes       speed limit set
 *   red for two seconds          didn't work
 *
 * Afterwards the remote goes into System OFF until the next press. (If the
 * button is still held by then, it first waits in System OFF for the release.)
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
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/printk.h>

#include <hal/nrf_gpio.h>
#include <hal/nrf_power.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>

BUILD_ASSERT(sizeof(CONFIG_COWBOY_BIKE_MAC) > 1 && CONFIG_COWBOY_PASSKEY != 0,
	     "Set your bike's address and passkey in secrets.conf "
	     "(copy secrets.conf.example)");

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
/* How long to wait for the bike once the press has been decided. */
#define BIKE_TIMEOUT_MS    15000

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
 * Two threads: the main thread times the press and drives the LEDs, the bike
 * thread connects, pairs and then does what the press asked for.
 *
 * The Bluetooth callbacks only post events for the bike thread. Sleeping or
 * sending from inside the callbacks can stall the Bluetooth host.
 */
#define EVT_CONNECTED    BIT(0)
#define EVT_SECURED      BIT(1)
#define EVT_SUBSCRIBED   BIT(2)
#define EVT_SENT         BIT(3)
#define EVT_READ         BIT(4)
#define EVT_DISCONNECTED BIT(5)
#define EVT_FAILED       BIT(6)

static K_EVENT_DEFINE(events);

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

static int send_command_with_checksum(const uint8_t *data, uint8_t len)
{
	/* a command is max 9 bytes, we add two more for the checksum */
	uint8_t final_data[11];
	int err;

	__ASSERT_NO_MSG(len <= 9);
	memcpy(final_data, data, len);
	sys_put_le16(CRC16(final_data, len), final_data + len);
	err = write_cmd(HANDLE_UART_WRITE, final_data, len + 2);
	k_msleep(100);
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

/* Read whether the bike is on, and write the opposite. */
static int bike_toggle_power(void)
{
	static const uint8_t on = 1;
	static const uint8_t off = 0;
	int err;
	bool is_on;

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
	is_on = read_data[0] == 0x01;
	printk("on/off state: %u byte(s), first 0x%02x, so turning %s\n", read_len, read_data[0],
	       is_on ? "off" : "on");
	err = write_cmd(HANDLE_ON_OFF, is_on ? &off : &on, 1);
	if (!err) {
		printk("Sent at %u ms\n", k_uptime_get_32());
	}
	return err;
}

static void subscribe(void);

static int persist_motor_settings(void)
{
	int err;

	k_msleep(300);
	err = send_command_with_checksum(write_flash, 9);
	if (err) {
		return err;
	}
	k_msleep(300);
	return send_command_with_checksum(close_flash, 9);
}

/* Field weakening, in 1/40.69ths of a percent. 0 = none. */
static const uint8_t no_field_weakening[] = {0x01, 0x10, 0x00, 0x81, 0x00, 0x01, 0x02, 0x00, 0x00};

static int set_bike_speed_limit(uint8_t speed_limit)
{
	int err;

	if (speed_limit < 20 || speed_limit > 40) {
		printk("not setting speed limit, has to be a good number, not %u\n", speed_limit);
		return -EINVAL;
	}
	printk("setting speed to %u\n", speed_limit);
	subscribe();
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

	return persist_motor_settings();
}

/*
 * Pure torque mode: the motor assists without a speed limit. (In 2022 this
 * also set 15% field weakening, {..., 0x02, 0x66}, for a higher top speed;
 * that isn't done here.)
 */
static int remove_bike_speed_limit(void)
{
	static const uint8_t pure_torque_mode[] = {1, 16, 0, 11, 0, 1, 2, 0, 1};
	int err;

	printk("removing the speed limit\n");
	subscribe();
	err = send_command_with_checksum(pure_torque_mode, 9);
	if (err) {
		return err;
	}

	k_msleep(300);
	err = send_command_with_checksum(no_field_weakening, 9);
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

static void connected(struct bt_conn *conn, uint8_t conn_err)
{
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
	printk("Disconnected (reason 0x%02x)\n", reason);
	last_disconnect_reason = reason;
	k_event_post(&events, EVT_DISCONNECTED);
}

static void security_changed(struct bt_conn *conn, bt_security_t level,
			     enum bt_security_err err)
{
	if (err) {
		printk("Security failed (err %d)\n", err);
		k_event_post(&events, EVT_FAILED);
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
	printk("Connection interval now %u.%02u ms, latency %u\n", interval * 125 / 100,
	       interval * 125 % 100, latency);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.security_changed = security_changed,
	.le_param_updated = le_param_updated,
};

static void passkey_entry(struct bt_conn *conn)
{
	printk("passkey requested, sending it\n");
	bt_conn_auth_passkey_entry(conn, CONFIG_COWBOY_PASSKEY);
}

static void cancel(struct bt_conn *conn)
{
	printk("pairing cancel\n");
}


static void pairing_failed(struct bt_conn *conn, enum bt_security_err reason)
{
	printk("pairing failed (reason %d)\n", reason);
	k_event_post(&events, EVT_FAILED);
}

static struct bt_conn_auth_cb conn_auth_callbacks = {
	.passkey_entry = passkey_entry,
	.cancel = cancel,
};

static struct bt_conn_auth_info_cb conn_auth_info_callbacks = {
	.pairing_failed = pairing_failed,
};

/*
 * Connect to the bike and pair. Now and then the radio link drops right after
 * connecting (0x3e, "failed to be established"), e.g. just after the bike
 * switched off, so that is retried. A timeout or a pairing error isn't.
 */
static int connect_and_pair(const bt_addr_le_t *address)
{
	int err;

	for (int attempt = 1; attempt <= 3; attempt++) {
		k_event_clear(&events, UINT32_MAX);
		last_disconnect_reason = 0;

		err = bt_conn_le_create(address, BT_CONN_LE_CREATE_CONN, FAST_CONN_PARAM,
					&default_conn);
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
		bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		k_event_wait(&events, EVT_DISCONNECTED, false, K_SECONDS(1));
		bt_conn_unref(default_conn);
		default_conn = NULL;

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
	bt_addr_le_t bike_address;
	int err;

	err = bt_enable(NULL);
	if (err) {
		printk("Bluetooth init failed (err %d)\n", err);
		return err;
	}
	bt_set_bondable(false);
	bt_conn_auth_cb_register(&conn_auth_callbacks);
	bt_conn_auth_info_cb_register(&conn_auth_info_callbacks);

	err = bt_addr_le_from_str(CONFIG_COWBOY_BIKE_MAC, "random", &bike_address);
	if (err) {
		printk("Bad bike address in secrets.conf (err %d)\n", err);
		return err;
	}

	err = connect_and_pair(&bike_address);
	if (err) {
		printk("Couldn't connect and pair (err %d)\n", err);
	}
	return err;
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
	k_sem_give(&bike_done);

	/* The LED shows the result meanwhile. */
	if (default_conn) {
		bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		k_event_wait(&events, EVT_DISCONNECTED, false, K_SECONDS(1));
	}
	k_sem_give(&bike_idle);
}

/* Wait for the bike thread. Blink green now and then to show we're busy. */
static int wait_for_bike(bool busy_blink)
{
	int64_t deadline = k_uptime_get() + BIKE_TIMEOUT_MS;

	while (k_sem_take(&bike_done, K_MSEC(450)) != 0) {
		if (k_uptime_get() > deadline) {
			printk("Gave up waiting for the bike\n");
			return -ETIMEDOUT;
		}
		if (busy_blink) {
			blink(&green_led, 1, 30, 0);
		}
	}
	bike_finished = true;
	return bike_result;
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
		gpio_pin_interrupt_configure_dt(&button, GPIO_INT_LEVEL_ACTIVE);
		printk("Powering off\n");
	}

	/* Write out the deferred log, or it's lost. */
	log_panic();

	/* A stale latch bit would wake us straight back up. */
	nrf_gpio_latches_read_and_clear(0, 1, &(uint32_t){0});
	sys_poweroff();
}

int main(void)
{
	uint32_t reset_cause = 0;
	int err;

	gpio_pin_configure_dt(&green_led, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&red_led, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&button, GPIO_INPUT);

	hwinfo_get_reset_cause(&reset_cause);
	hwinfo_clear_reset_cause();
	printk("Booted in %u ms (reset cause 0x%x, woken by pins 0x%x%s), button %d\n",
	       boot_us() / 1000, reset_cause, woken_by, release_wake ? ", release" : "",
	       button_pressed());

	if (release_wake || !(button_pressed() || (woken_by & BIT(button.pin)))) {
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
		wait_for_bike(false);
		shut_down();
	}

	err = wait_for_bike(gesture != GESTURE_VERY_LONG);
	gpio_pin_set_dt(&red_led, 0);
	if (err) {
		printk("Didn't work (err %d)\n", err);
		gpio_pin_set_dt(&red_led, 1);
		k_msleep(2000);
	} else if (gesture == GESTURE_LONG) {
		blink(&red_led, 3, 400, 400);
	} else {
		if (gesture == GESTURE_VERY_LONG) {
			/* a gap between the solid red and the green */
			k_msleep(200);
		}
		gpio_pin_set_dt(&green_led, 1);
		k_msleep(1000);
	}
	shut_down();
}
