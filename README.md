nRF52 Cowboy e-bike remote control fob
====

I wanted to control my awesome Cowboy bike without my phone. I set out to create a car key remote control using a bluetooth SoC.

I'm using a Volkswagen (VW) 3 button key fob. You can find them for about EUR 6 online.

This is a work in progress, the code is terrible, I have very little electronics experience and this is my first ever NRF, BLE or custom PCB project. Not the combination of these three, I've never done any of them before.

This prototype works and I'm using it now.

It's using diodes to only power the SoC when you keep pressing a key.

![P1](p1.JPG)

![P2](p2.JPG)

![P3](p3.JPG)

The next step is to create a proper PCB. You can find the data below. The board should be 1mm thick to fit in the VW enclosure.

## Code

There are two samples, one for ESP32 ( sketch_esp32_cowboy.ino ) which I used to get started. There is also one for the NRF Connect SDK (src/main.c) which I am using. In the key fob I started using an NRF52805 module (the smallest and cheapest) which works well. It fits better than the BT832A which I used previously.

You will need the 6 digit passkey for your bike. The remote learns it, and which bike is yours, from a web page over Bluetooth (see "Setting up a remote" below), so nothing about your bike is built into the firmware.

For flashing the SoC you need an NRF52-dk. You can reportedly also use an esp32 to flash, but I've not used it.

### Building and flashing

This builds with nRF Connect SDK v3.4.3 (Zephyr 4.4). Install it with [nRF Util](https://www.nordicsemi.com/Products/Development-tools/nRF-Util):

```sh
nrfutil install sdk-manager device
nrfutil sdk-manager install v3.4.3
```

Flashing also needs the [SEGGER J-Link software](https://www.segger.com/downloads/jlink/) (the `.deb` installs the udev rules too).

`west.sh` runs west inside the SDK's toolchain.

The remote takes firmware updates over Bluetooth (see "Updating the firmware" below), but only ones signed with your own key. It's kept outside the repository, in `~/vault/cowboy-remote-signing-keys/mcuboot-key.pem`, and the build stops if it isn't there. Make it once, before the first build:

```sh
mkdir -p -m 700 ~/vault/cowboy-remote-signing-keys
nrfutil sdk-manager toolchain launch --ncs-version v3.4.3 -- \
  python3 ~/ncs/v3.4.3/bootloader/mcuboot/scripts/imgtool.py keygen -t ecdsa-p256 \
  -k ~/vault/cowboy-remote-signing-keys/mcuboot-key.pem
```

To use a key somewhere else, build with `-- -DSB_CONFIG_BOOT_SIGNATURE_KEY_FILE=\"<path>\"`. Keep a backup of it: remotes flashed with a key only take updates signed with that key, and without it the only way to update them is with a cable, which on a locked remote erases the bike too.

The firmware is now for a remote with one button, a green LED and a red LED (see "What does it do?" below). The remote itself is a round beacon board marked "MS76SF6 V1.0": an nRF52832 with the button on P0.13, the green LED on P0.17 and the red LED on P0.18 (board files in `boards/cowboy/cowboy_remote`). Wire its four debug pads (VDD, GND, SWDIO, SWDCLK) to the DK's "Debug out" header, then:

```sh
./west.sh build -b cowboy_remote -d build-remote
./west.sh flash -d build-remote
```

This flashes two things: MCUboot, the bootloader that installs updates, and the firmware.

* Boards like this come read-protected. The first time, unlock it with `nrfutil device recover`, which erases it, original firmware included.
* The firmware locks the board again when it first starts (it sets `UICR.APPROTECT`), so nobody can read the bike's passkey out of it. Flashing it with a cable after that needs `nrfutil device recover` first, which erases everything, the bike included. Updates over Bluetooth don't.
* After flashing, power-cycle the board once. Until then it stays in debug mode, where its sleep is only emulated and draws far more current.
* It doesn't log: MCUboot and two copies of the firmware only just fit in its flash. The LEDs tell you what happened.

To try it on an nRF52 DK instead: Button 1 is the button, LED 1 is green and LED 2 is red. The DK doesn't lock itself.

```sh
./west.sh build -b nrf52dk/nrf52832 -d build-dk832
./west.sh flash -d build-dk832
```

For messages on the DK's serial port (115200 baud), build with `debug.conf`:

```sh
./west.sh build -b nrf52dk/nrf52832 -d build-debug -- -DEXTRA_CONF_FILE=debug.conf
```

The 3-button version for the VW key fob is commit `2444188`. Its targets are still in `boards/` but don't build with the one-button firmware: `nrf52dk/nrf52805` (the DK pretending to be an nRF52805) and `cowboy_fob` (the BC805M on the PCB in `pcb-design/`, flashed through the DK's "Debug out" header). If a BC805M refuses to be flashed (newer BC805M-p modules ship with access port protection), add `--recover` to the flash command once; it erases the chip.

### Setting up a remote

A remote doesn't know your bike until you tell it, from `web-key-programming/index.html` in Chrome or Edge (Android, Windows, macOS, ChromeOS, or Linux with `chrome://flags/#enable-experimental-web-platform-features` on if needed). Browsers only allow Bluetooth on secure pages, so serve it from `localhost` (or over https):

```sh
python3 -m http.server 8000 --bind 127.0.0.1 --directory web-key-programming
```

and open http://localhost:8000.

1. Put the remote in setup mode: press its button five times quickly, until the green LED stays on. A new remote goes into setup mode on its first press, and also right after flashing. Do it away from the bike: the first of the five presses still switches the bike on or off if it's in range.
2. Connect to it from the page. The remote searches for bikes (anything called "Cowboy", or advertising the bike's service), and you pick yours. The bike shows up only while nothing else is connected to it, like the Cowboy app or a computer that paired with it.
3. Type the passkey. The remote pairs with the bike to check it and keeps the bike and the passkey only if that works. Then it switches itself off, ready to use.

The remote stores them in its flash. They can be written over Bluetooth but not read back. The round remote locks its debug port too, so they can't be read out that way either; lock a DK yourself if it matters (`nrfutil device protection-set All`). Reflashing and firmware updates don't erase them; `nrfutil device recover` does, and unlocks the chip.

While you set it up, the passkey goes from the browser to the remote unencrypted. That's no weaker than the bike itself, whose legacy pairing can be cracked by anyone who records it pairing, but do it somewhere quiet.

The setup service is described above `setup_mode()` in `src/main.c`. Setup mode ends after a press, or after three minutes without anything happening.

### Updating the firmware

Connect to the remote from the setup page as above (five presses). The page shows the remote's firmware version, and says when there's a newer one:

1. "Install" sends it to the remote: about 30 seconds.
2. The remote restarts, and MCUboot swaps the new firmware in: about 10 seconds, with the LEDs off.
3. The new firmware starts in setup mode, and the page reconnects to it by itself and shows the new version. Press the button once to leave setup mode.

The remote keeps its bike. A new firmware runs on trial until the page has reconnected to it, or it has connected to the bike: if neither happens (say it can't do Bluetooth), the next press puts the old firmware back. Setup mode doesn't time out while an update is coming in.

MCUboot only installs firmware signed with your key. The page only offers firmware for the same board (the round remote's for the round remote, the DK's for a DK), and checks it in what you pick with "install a firmware file" too.

To release a version, raise it in `VERSION`, then:

```sh
./web-key-programming/build-firmware.sh
```

That builds both boards and puts the signed images and `firmware.json` in `web-key-programming/firmware/`, where the page looks for them. Remotes running an older version are offered the new one. "Install a firmware file" takes any signed build too (`zephyr.signed.bin` in a build directory), older or the same version after a warning.

The flash (512 KB): MCUboot in the first 40 KB, two 224 KB slots for the firmware (the one that runs, and room for an update), and the bike in the last 24 KB, where it was before there was a bootloader. MCUboot adds about 1.5 ms to a press.

### Web Bluetooth remote

`web/` is a web page that does what the fob does, and more. It has no build step, and no address or passkey in it. So far it has been used on one bike, from Chrome on Linux.

* It needs Chrome or Edge on Android, Windows, macOS, ChromeOS or Linux (on Linux you may have to turn on `chrome://flags/#enable-experimental-web-platform-features`), or the Bluefy browser on an iPhone. Safari and Firefox have no Web Bluetooth.
* Browsers only allow Bluetooth on secure pages, so open it from `localhost` or over https (on a phone, from GitHub Pages for example). Locally:

  ```sh
  python3 -m http.server --directory web 8000
  ```

  and open http://localhost:8000.
* Choose the bike in the browser's device list. That lists everything nearby, as we don't know what the bike advertises.
* A web page can't pair or hand over a passkey; the operating system does that. When it connects, the page reads the on/off state and subscribes to the bike's notifications. The bike should refuse those on an unencrypted link, and then your phone or computer pairs and asks you for the 6-digit passkey. It remembers the pairing, so you type the passkey once. If you're never asked and connecting fails, pair the bike in the system's Bluetooth settings first.
* Unlike the fob, which pairs from scratch every time, the phone or computer keeps a bond with the bike.
* The page logs every step to the browser console (filter on `[cowboy]`), with its best guess at what went wrong.

The page has three tabs:

* **Remote**: the fob's buttons, and **Remove speed limit**. That puts the motor controller in torque mode without speed limiting (register 11 = 1), and sets field weakening (register 129) to 15 % of the rated motor current, like the fob's very long press. It reads both back and stores them, but only when something changed, as every store wears the controller's flash. **Speed limit 25 km/h** undoes both, as it sets everything the way the fob does. Both buttons read the motor settings back before storing them, which the fob doesn't. The fob itself still sets 24 km/h on trunk + unlock. Things to know before removing the limit:
  * Above 25 km/h the bike is no longer a legal pedelec in the EU, and Cowboy voids the warranty of bikes whose motor controller was changed.
  * Without field weakening, Cowboy Untamed reports a top speed of about 29 km/h. With it the bike gets faster; by how much isn't known. It also draws more current at speed: more battery, more heat.
  * On the bike this was tried on, the motor temperature reads 0 °C (register 261): the controller probably can't sense motor heat, and only its time-based overload limit protects the motor.
  * Untamed reports that on Cowboy firmware 4.21 (Adaptive Power 2.0), the motor loses power after a full stop once the limit is removed.
* **Live**: graphs over time, twice a second. They show the motor controller's speed, power, currents, pedal torque and cadence, torque sensor voltage, battery voltage and charge, and temperatures. They also show what the bike streams on its own dashboard characteristic (`c0b0a00a`). The unit of some of those fields isn't known, so they are graphed as raw numbers. Download CSV saves the readings.
* **Settings**: **Read settings** reads the bike's speed limit, lights and auto lock, and the motor controller settings that matter, in a few seconds. Press **Refresh** to read them again. It explains each one: speed regulation, field weakening, assist gain, the power map, the torque sensor offset and its drift, faults and warnings. **Read all registers** reads all 512 registers of the motor controller, an ASI BAC, which takes from 10 seconds to over a minute. It shows each register with ASI's name, unit and scale, and saves them as CSV or JSON. Both only read.

The motor controller only answers while the bike is on, so turn it on first.

The register meanings come from [ASI's parameter dictionary](https://support.acceleratedsystems.com/BAC6/reference/parameter_dictionary/) (`web/asi_registers.js`), [Bronco](https://github.com/runerune/BroncoUnleashed), and the Cowboy Untamed and Unleashed documentation.

#### Pairing on Linux

Chrome on Linux may not ask for the passkey at all; subscribing then fails with "GATT Error Unknown.". Pair the bike with `bluetoothctl` once, outside the browser. Start it:

```sh
bluetoothctl
```

and type these at its prompt, with your bike's address:

```text
agent off
agent KeyboardOnly
default-agent
pairable on
scan on
```

`pairable on` matters: with the adapter not pairable, Linux pairs without keeping the keys, and the next connection fails again. Wait until the bike's address shows up, then:

```text
scan off
pair AA:BB:CC:DD:EE:FF
```

Type the passkey when it asks. `info AA:BB:CC:DD:EE:FF` should now say `Bonded: yes`. Then `pairable off`, `quit`, and connect from the page again. If it still fails, `sudo btmon` shows what the bike answers: look for "Error Response" and "SMP".

## What does it do?

Press the button and the remote wakes up and connects to the bike while you're still holding it. How long you hold it decides what it does:

* Short press -> turns the bike on or off.
* Long press: at 1.5 s the red LED flashes once. Let go then -> 25 km/h speed limit (`CONFIG_COWBOY_SPEED_LIMIT`), confirmed in green by the countdown played backwards: on for a second, then flashes that slow down.
* Very long press: keep holding past 3 s. The red LED blinks faster and faster until it stays on -> no speed limit at all, and 15 % field weakening (`CONFIG_COWBOY_FIELD_WEAKENING`) for a higher top speed, confirmed in green by the same countdown: flashes that speed up, then on for a second. Let go while it's blinking to cancel. A long press sets field weakening back to 0. Both switch the bike on first if it's off, and leave it on: the motor controller only listens while the bike is on. Things to know:
  * Without a speed limit the bike isn't legal on public roads in the EU, and Cowboy voids the warranty of bikes whose motor controller was changed.
  * Field weakening takes the bike past the roughly 29 km/h it reaches without it; by how much isn't known. It also draws more current at speed: more battery, more heat.
  * On the bike this was tried on, the motor temperature reads 0 °C (register 261): the controller probably can't sense motor heat, and only its time-based overload limit protects the motor.
  * Every speed limit change is saved in the motor controller's flash, which counts its saves.

Five short presses in a row start setup mode (see "Setting up a remote" above).

The green LED blinks briefly while it's busy. Green for a second means the bike switched on or off, red for two seconds means it didn't work. The speed limit flashes only come once the remote has read the new settings back from the motor controller, and the motor controller has confirmed saving them in its flash. The red LED fading out over two seconds means the remote has switched itself off until the next press. If it ever starts without a press, it first shows why: one long red flash when the battery went in or its voltage dipped too far, five quick red flashes after a crash. In setup mode, green blinks while a firmware update comes in. A short press gets its command to the bike 0.2 to 1 s after you press; most of that is waiting for the bike's advertisement. The speed limit settings are stored in the bike's motor controller, so they stay after switching off.

The 3-button VW fob (commit `2444188`) did this:

* Long-press on unlock -> turns bike on
* Long-press on lock -> turns bike off
* Long-press trunk -> toggle light on/off
* Long-press trunk + long-press unlock -> go to 24 km/h speed limit
* Long-press trunk + long-press lock -> go to 25 km/h speed limit

## Costs

* Lots of time...
* Key enclosure: 6 EUR
* PCB: 0.5 EUR
* BC805M SoC: 4 EUR
* SMD parts: 0.5 EUR
* Sticker: 1 EUR (if you order 50 pieces)

Total: 12 EUR.

So one key is about Naturally there are also S&H costs. In low volumes this is about 2 times the component costs.

## Schematic

NOTE: The PCB design is untested, I'm waiting for the shipments.

UPDATE: the PCB has some minor problems, like the pin-hole alignment in the bottom left corner, and the height of some of the switches is wrong for some reason. Other than that, it seems to be working fine.

I designed this using easyeda.com and ordered the PCB and components through their site.

In the pcb-design folder you'll find the Gerber files for the enclosure.

![Schematic](pcb-design/Schematic_Cowboy-key_2022-04-16.svg)


![Design](pcb-design/PCB_PCB_Cowboy-key_2022-04-16.svg)


TO DO:
- order a reference PCB from a blank key so we can see the thickness, size of the buttons, proper alignment etc.
- re-do the design in EasyEDA, I didn't save it last time...
- the rear hole is not properly aligned and the rear end extends just a bit (0.1 - 0.2mm) too much
- the diodes do not fit in a blank case, reposition them
- the bc805m module can fit but needs better alignment. it has 0.05mm wiggle room in the ideal spot
- for the programming it'd be great if there is a flat/flex cable debug port
- the diode design doesn't work on the PCB. How does it work in the prototype?? (maybe it's the white vs red led?)
- measure the new beta version and see how long the battery lasts..

## Original board measurements

For reference I ordered an original VW key fob PCB. Here are the measurements of that:
- board thickness: 1mm
- width: 36mm
- height: 21.1mm
- height short: 10.6mm
- width short: 30mm
- button height: 3.5mm
- battery spring height: 1.9mm

![Original PCB Back](original-pcb-back.jpg)
![Original PCB Back - Measurements 1](original-pcb-back-with-measurements-pt1.jpg)
![Original PCB Front](original-pcb-front.jpg)
![Original PCB Front - Measurements 1](original-pcb-front-with-measurements-pt1.jpg)
![Original PCB Front - Measurements 2](original-pcb-front-with-measurements-pt2.jpg)
![Original PCB Front - Measurements 3](original-pcb-front-with-measurements-pt3.jpg)

Here it is in the enclosure:

![Original PCB fit](original-pcb-in-enclosure.jpg)

![Original PCB fit back](original-pcb-back-enclosure.jpg)

Note that it as about 1mm clearance at the edge. We need that space for our own version as the BC805m needs all the space it can get.

## How can you help?

If you see stupid mistakes or other room for improvement, let me know! I'm a n00b.

## Do you need help?

Submit an issue if you need some pointers to get it to work, but I give 0 guarantees or warranty.

## The key stickers

On the back of the key fob you can place a 14mm sticker. These are called Doming 3D stickers and can be ordered in NL from e.g:

* https://mijn.stickerwinkel.com/
* https://www.drukwerkdeal.nl/nl/delivery

The Cowboy logo is included in this repo if you want to order.

Stickers cost about 60 euros for 1 to 50 pieces...
