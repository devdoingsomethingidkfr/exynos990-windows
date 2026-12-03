# Side keys and battery

Two drivers, both untested on hardware, both the same on all six S20 phones.

## Side keys (`r8skeys`, `ACPI\RWOA0006`)

| Key | Pin | In Windows |
|---|---|---|
| Volume up | gpa0-3 | volume up (shows the volume flyout) |
| Volume down | gpa0-4 | volume down |
| Power | gpa2-4 | power button (Windows does what Power Options > "When I press the power button" says) |

The pins are polled every 20 ms (no interrupt). `PowerKey` (DWORD, under the device's
`Device Parameters`, then restart): 2 = power button (default), 1 = Windows key, with
power + volume down = Ctrl+Alt+Del (this makes the driver a HID keyboard, and Windows
then stops popping the touch keyboard up by itself), 0 = nothing.

Set Control Panel > Power Options > "Choose what the power buttons do" to "Turn off the
display" (or "Shut down"): sleep isn't supported on this phone yet.

Checking it: Device Manager > Human Interface Devices > "Galaxy S20 side keys".
Its `Device Parameters` key counts presses (`Presses`, `LastKeys`: bit 0 up, 1 down, 2 power)
and records the pin functions it found (`Con`).

## Battery (`r8sbatt`, `ACPI\RWOA0007`)

Reads the MAX77705 fuel gauge (0x36) and charger (0x69) over the HSI2C_7 pins
(gpp1-6/7), bit-banged because Windows has no driver for Samsung's I2C controller.
For the battery it only reads; charging is whatever the MAX77705 does on its own.

The same driver also runs the USB-C port's power role (it's the same chip): every
500 ms it reads the USB-C controller's CC state. An OTG device (we are the power
source) gets the 5 V boost and the D+/D- switch routed to the USB PHY; a charger,
a PC or nothing gets buck + charging and no boost. `CcStat` (0 none, 1 charger/PC,
2 OTG device), `ChargerMode` and `OtgOn` in `Device Parameters` show what it did, and
`Usb*` the USB controller's registers at the last OTG attach.

Windows gets: percentage (the gauge's own RepSOC), plugged in / charging, voltage,
discharge rate, time left, cycle count, temperature.

Checking it: Device Manager > Batteries > "Galaxy S20 battery (MAX77705)". Its
`Device Parameters` key has `Found` (0 = the fuel gauge did not answer, otherwise
the GPIO used as SCL), `Percent`, `mV`, `mA`, `Online`.

Capacity in mAh needs the sense resistor, which Samsung's driver calls
`fg_resistor`: 2 on the S20 FE / S20 / S20+, 5 on the S20 Ultra. The driver guesses
from the gauge's DesignCap register; set `FgResistor` (DWORD) to force it. The
percentage does not depend on it.

### Hubs and OTG devices not detected (2026-12-03)

On the S20 FE a charger attached (CcStat 1) but a USB-C hub never did (CcStat 0, no 5 V),
while the same hub worked in TWRP. At start the driver now reads the CCIC's CC settings
(registry UsbcCcCtrl1/2/3, UsbcCtrlReg3; 0x100 = no answer) and does what Samsung's
max77705_usbc probe does: clears the lock-error bit (CTRLREG3 bit 1) and makes sure
CCCTRL1 has CCSrcSnk | CCSnkSrc | CCDetEn (0x19, dual role). UsbcFixed: bit 0 = lock error
cleared, bit 1 = CCCTRL1 written. UsbcFix = 0 (DWORD) turns this off.
