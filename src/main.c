/*
 * Cowboy e-bike key fob.
 *
 * Hold a button: the fob connects to the bike over Bluetooth, does one thing
 * and switches itself off again.
 *
 *   unlock                 -> turn the bike on
 *   lock                   -> turn the bike off
 *   trunk                  -> toggle the lights
 *   trunk, then + unlock   -> speed limit 24 km/h
 *   trunk, then + lock     -> speed limit 25 km/h
 *
 * The LED is on while it works. When it flashes rapidly you can let go.
 * Slow flashes mean something went wrong: 10 = couldn't connect or pair,
 * 5 = connected but a command failed.
 *
 * WARNING: hobby code. The GATT handles and commands below are hard-coded for
 * my Cowboy 3 and were found by sniffing the app's traffic.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/printk.h>
#include <zephyr/init.h>

#include <hal/nrf_gpio.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>

BUILD_ASSERT(sizeof(CONFIG_COWBOY_BIKE_MAC) > 1 && CONFIG_COWBOY_PASSKEY != 0,
	     "Set your bike's address and passkey in secrets.conf "
	     "(copy secrets.conf.example)");

enum action {
	DO_NOTHING,
	DO_TURN_ON,
	DO_TURN_OFF,
	DO_TOGGLE_LIGHTS,
	DO_RESET_SPEED_LIMIT,
	DO_CUSTOM_SPEED_LIMIT,
};

/* GATT handles on the bike. */
#define HANDLE_ON_OFF      0x19 /* c0b0a001-18eb-499d-b266-2f2910744274 */
#define HANDLE_UART_WRITE  0x38 /* 6e400002-b5a3-f393-e0a9-e50e24dcca9e */
#define HANDLE_UART_NOTIFY 0x3a /* the bike answers here */
#define HANDLE_UART_CCC    0x3b

static const uint8_t light_off_cmd[] = {0x0A, 0x10, 0x00, 0x01, 0x00, 0x01, 0x02, 0x00, 0x00};
static const uint8_t light_on_cmd[] = {0x0A, 0x10, 0x00, 0x01, 0x00, 0x01, 0x02, 0x00, 0x01};
static const uint8_t write_flash[] = {0x01, 0x10, 0x01, 0xff, 0x00, 0x01, 0x02, 0x7f, 0xff};
static const uint8_t close_flash[] = {0x01, 0x10, 0x01, 0xff, 0x00, 0x01, 0x02, 0x00, 0x00};
static const uint8_t read_light[] = {0x0a, 0x03, 0x00, 0x01, 0x00, 0x01};

static const struct gpio_dt_spec lock_button = GPIO_DT_SPEC_GET(DT_ALIAS(lock_button), gpios);
static const struct gpio_dt_spec trunk_button = GPIO_DT_SPEC_GET(DT_ALIAS(trunk_button), gpios);
static const struct gpio_dt_spec unlock_button = GPIO_DT_SPEC_GET(DT_ALIAS(unlock_button), gpios);
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(status_led), gpios);

/*
 * The Bluetooth callbacks only post events; the main thread does the work.
 * Sleeping or sending from inside the callbacks can stall the Bluetooth host.
 */
#define EVT_CONNECTED    BIT(0)
#define EVT_SECURED      BIT(1)
#define EVT_SUBSCRIBED   BIT(2)
#define EVT_NOTIFIED     BIT(3)
#define EVT_SENT         BIT(4)
#define EVT_DISCONNECTED BIT(5)
#define EVT_FAILED       BIT(6)

static K_EVENT_DEFINE(events);

static struct bt_conn *default_conn;
static uint8_t last_disconnect_reason;
static struct bt_gatt_subscribe_params subscribe_params;
static uint8_t notified_data[20];
static uint16_t notified_len;

/* Wait for `want`. Gives up early if the link drops or pairing fails. */
static bool wait_for(uint32_t want, k_timeout_t timeout)
{
	uint32_t got = k_event_wait(&events, want | EVT_DISCONNECTED | EVT_FAILED, false, timeout);

	return (got & want) != 0;
}

static void flash(int times, int speed)
{
	for (int i = 0; i < times; i++) {
		gpio_pin_set_dt(&led, i % 2);
		k_msleep(speed);
	}
	gpio_pin_set_dt(&led, 0);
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

static int bike_turn_on(void)
{
	static const uint8_t on = 1;

	printk("turning on\n");
	return write_cmd(HANDLE_ON_OFF, &on, 1);
}

static int bike_turn_off(void)
{
	static const uint8_t off = 0;

	printk("turning off\n");
	return write_cmd(HANDLE_ON_OFF, &off, 1);
}

static int bike_toggle_lights(void)
{
	int err;
	bool lights_on;

	k_event_clear(&events, EVT_NOTIFIED);
	err = send_command_with_checksum(read_light, sizeof(read_light));
	if (err) {
		return err;
	}
	if (!wait_for(EVT_NOTIFIED, K_SECONDS(3))) {
		printk("No answer about the lights\n");
		return -ETIMEDOUT;
	}

	k_msleep(300);
	/* Anything other than a clear "on" means we turn them on. */
	lights_on = notified_len == 7 && notified_data[4] == 0x01;
	printk("turning lights %s\n", lights_on ? "off" : "on");
	return send_command_with_checksum(lights_on ? light_off_cmd : light_on_cmd, 9);
}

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

static int set_bike_speed_limit(uint8_t speed_limit)
{
	int err;

	if (speed_limit < 20 || speed_limit > 40) {
		printk("not setting speed limit, has to be a good number, not %u\n", speed_limit);
		return -EINVAL;
	}
	printk("setting speed to %u\n", speed_limit);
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
	/* field weakening of 0 */
	static const uint8_t d3[] = {0x01, 0x10, 0x00, 0x81, 0x00, 0x01, 0x02, 0x00, 0x00};
	err = send_command_with_checksum(d3, 9);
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

	notified_len = MIN(length, sizeof(notified_data));
	memcpy(notified_data, data, notified_len);
	k_event_post(&events, EVT_NOTIFIED);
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
 * notifications, so subscribe first whatever we're going to do.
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
	printk("Connected\n");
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
	printk("security changed, level is now: %u\n", level);
	if (level >= BT_SECURITY_L2) {
		k_event_post(&events, EVT_SECURED);
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.security_changed = security_changed,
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

static void pairing_complete(struct bt_conn *conn, bool bonded)
{
	printk("Pairing complete\n");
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
	.pairing_complete = pairing_complete,
	.pairing_failed = pairing_failed,
};

/*
 * Connect to the bike and pair. Now and then the radio link drops right after
 * connecting (0x3e, "failed to be established"), e.g. just after the bike
 * switched off, so that and a connect timeout are retried. Pairing errors
 * aren't.
 */
static int connect_and_pair(const bt_addr_le_t *address)
{
	int err;

	for (int attempt = 1; attempt <= 3; attempt++) {
		k_event_clear(&events, UINT32_MAX);
		last_disconnect_reason = 0;

		err = bt_conn_le_create(address, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT,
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

		if (last_disconnect_reason != BT_HCI_ERR_CONN_FAIL_TO_ESTAB &&
		    last_disconnect_reason != BT_HCI_ERR_UNKNOWN_CONN_ID) {
			return -EIO;
		}
		printk("Link didn't come up (0x%02x), trying again\n", last_disconnect_reason);
		/* the stack lets go of the old connection just after the callback */
		k_msleep(200);
	}
	return -ETIMEDOUT;
}

static FUNC_NORETURN void shut_down(void)
{
	const struct gpio_dt_spec *buttons[] = {&lock_button, &trunk_button, &unlock_button};

	if (default_conn) {
		bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		k_event_wait(&events, EVT_DISCONNECTED, false, K_MSEC(500));
	}

	/* tell the user that we are good to shut down */
	flash(20, 50);

	/*
	 * Wake up from System OFF when a button is pressed. On the fob the
	 * diodes cut the power when you let go anyway, but on a DK this is how
	 * the next press works. A button that is still held isn't armed, or it
	 * would wake us straight away and repeat the action.
	 */
	for (int i = 0; i < 30 && (gpio_pin_get_dt(&lock_button) > 0 ||
				   gpio_pin_get_dt(&trunk_button) > 0 ||
				   gpio_pin_get_dt(&unlock_button) > 0);
	     i++) {
		k_msleep(100);
	}
	for (int i = 0; i < ARRAY_SIZE(buttons); i++) {
		if (gpio_pin_get_dt(buttons[i]) == 0) {
			gpio_pin_interrupt_configure_dt(buttons[i], GPIO_INT_LEVEL_ACTIVE);
		}
	}

	/* A stale latch bit would wake us straight back up. */
	nrf_gpio_latches_read_and_clear(0, 1, &(uint32_t){0});

	printk("Powering off\n");
	sys_poweroff();
}

/* GPIO latch bits read at boot: which pins woke us from System OFF. */
static uint32_t woken_by;

/*
 * A quick tap can be over before the kernel has finished booting, and then
 * gpio_pin_get() never sees it. The GPIO LATCH register remembers which pin's
 * wake-up condition fired and survives the wake-up reset, so read it here,
 * before any driver gets the chance to clear it.
 */
static int read_wake_latch(void)
{
	nrf_gpio_latches_read_and_clear(0, 1, &woken_by);
	return 0;
}
SYS_INIT(read_wake_latch, PRE_KERNEL_1, 0);

/* The button is held now, or it was the one that woke us up. */
static bool pressed_or_woke_us(const struct gpio_dt_spec *button)
{
	return gpio_pin_get_dt(button) > 0 || (woken_by & BIT(button->pin));
}

static bool any_button_pressed(void)
{
	return gpio_pin_get_dt(&lock_button) > 0 || gpio_pin_get_dt(&trunk_button) > 0 ||
	       gpio_pin_get_dt(&unlock_button) > 0;
}

static enum action read_buttons(void)
{
	uint32_t started_ms = k_uptime_get_32();
	uint32_t reset_cause = 0;
	int waited_ms = 0;

	/*
	 * The press that woke us may still be bouncing, so give it up to half
	 * a second. Busy-wait: this runs before anything else needs the CPU.
	 */
	while (!any_button_pressed() && !pressed_or_woke_us(&lock_button) &&
	       !pressed_or_woke_us(&trunk_button) && !pressed_or_woke_us(&unlock_button) &&
	       waited_ms < 500) {
		k_busy_wait(10 * USEC_PER_MSEC);
		waited_ms += 10;
	}

	hwinfo_get_reset_cause(&reset_cause);
	hwinfo_clear_reset_cause();
	printk("Started at %u ms (reset cause 0x%x, woken by pins 0x%x), button seen after "
	       "%d ms: lock %d trunk %d unlock %d\n",
	       started_ms, reset_cause, woken_by, waited_ms, gpio_pin_get_dt(&lock_button),
	       gpio_pin_get_dt(&trunk_button), gpio_pin_get_dt(&unlock_button));

	if (pressed_or_woke_us(&trunk_button)) {
		/* give the user a second to add lock or unlock */
		k_msleep(1000);
		if (gpio_pin_get_dt(&lock_button) > 0) {
			return DO_RESET_SPEED_LIMIT;
		} else if (gpio_pin_get_dt(&unlock_button) > 0) {
			return DO_CUSTOM_SPEED_LIMIT;
		}
		return DO_TOGGLE_LIGHTS;
	} else if (pressed_or_woke_us(&unlock_button)) {
		return DO_TURN_ON;
	} else if (pressed_or_woke_us(&lock_button)) {
		return DO_TURN_OFF;
	}
	return DO_NOTHING;
}

static int do_action(enum action action)
{
	int err;

	switch (action) {
	case DO_TURN_ON:
		return bike_turn_on();
	case DO_TURN_OFF:
		return bike_turn_off();
	case DO_TOGGLE_LIGHTS:
		return bike_toggle_lights();
	case DO_RESET_SPEED_LIMIT:
		err = set_bike_speed_limit(25);
		if (!err) {
			flash(5, 300);
		}
		return err;
	case DO_CUSTOM_SPEED_LIMIT:
		err = set_bike_speed_limit(24);
		if (!err) {
			flash(15, 100);
		}
		return err;
	default:
		return 0;
	}
}

int main(void)
{
	bt_addr_le_t bike_address;
	enum action action;
	int err;

	gpio_pin_configure_dt(&led, GPIO_OUTPUT_ACTIVE);
	gpio_pin_configure_dt(&lock_button, GPIO_INPUT);
	gpio_pin_configure_dt(&trunk_button, GPIO_INPUT);
	gpio_pin_configure_dt(&unlock_button, GPIO_INPUT);

	action = read_buttons();
	gpio_pin_set_dt(&led, 0);
	printk("Action: %d\n", action);
	if (action == DO_NOTHING) {
		shut_down();
	}

	err = bt_enable(NULL);
	if (err) {
		printk("Bluetooth init failed (err %d)\n", err);
		flash(10, 500);
		shut_down();
	}
	bt_set_bondable(false);
	bt_conn_auth_cb_register(&conn_auth_callbacks);
	bt_conn_auth_info_cb_register(&conn_auth_info_callbacks);

	err = bt_addr_le_from_str(CONFIG_COWBOY_BIKE_MAC, "random", &bike_address);
	if (err) {
		printk("Bad bike address in secrets.conf (err %d)\n", err);
		flash(10, 500);
		shut_down();
	}

	gpio_pin_set_dt(&led, 1);
	err = connect_and_pair(&bike_address);
	if (err) {
		printk("Couldn't connect and pair (err %d)\n", err);
		flash(10, 500);
		shut_down();
	}

	subscribe();
	if (do_action(action)) {
		flash(5, 500);
	}
	shut_down();
}
