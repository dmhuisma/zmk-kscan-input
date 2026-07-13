# zmk-kscan-input

`zmk-kscan-input` is an external ZMK module that adapts Zephyr Input subsystem
`INPUT_EV_KEY` events into ordinary ZMK kscan row/column events.

That means an input driver such as `adc-keys`, `gpio-keys`, a capacitive touch
controller, or a future Zephyr key-like input device can feed the normal ZMK
keymap path. From ZMK's keymap perspective, the adapter behaves like any other
keyboard scanner.

## Architecture

The module provides a standard `struct kscan_driver_api` implementation with:

- `compatible = "zmk,kscan-input"`
- one `input-device` phandle
- a `mappings` table of `<input-code row column>` tuples

At boot the driver validates the mappings and builds a fixed open-addressed
lookup table. Runtime event handling is then:

1. Ignore events that are not `INPUT_EV_KEY`.
2. Look up `event.code`.
3. Suppress duplicate observed press or release states.
4. If enabled, wait for the complete mapped input state to remain unchanged
   for the debounce period.
5. Emit the resulting kscan state changes.

There is no heap allocation. Optional device-wide deferred debouncing requires
the complete input state to remain unchanged for the configured period before
it is reported. This prevents a changing ADC resistor-ladder voltage from
briefly being interpreted as a different key. The originating input driver may
also perform its own filtering for additional noise rejection.

## Supported Devices

Any Zephyr Input subsystem device can be used if it reports key events:

- `adc-keys`
- `gpio-keys`
- capacitive touch buttons
- hall-effect button drivers
- other drivers that call `input_report_key()`

Only `INPUT_EV_KEY` is adapted today. Absolute, relative, pointer, encoder, and
gesture events are intentionally ignored for now.

## Devicetree

Include Zephyr's input code definitions, create or reference an input device,
then add a kscan node:

```dts
#include <zephyr/dt-bindings/input/input-event-codes.h>

/ {
    adc_buttons: adc-buttons {
        compatible = "adc-keys";
        io-channels = <&adc 0>;
        keyup-threshold-mv = <3300>;

        button0 {
            press-thresholds-mv = <1700>;
            zephyr,code = <INPUT_KEY_0>;
        };

        button1 {
            press-thresholds-mv = <2200>;
            zephyr,code = <INPUT_KEY_1>;
        };
    };

    kscan0: kscan {
        compatible = "zmk,kscan-input";
        input-device = <&adc_buttons>;
        debounce-period-ms = <30>;
        mappings = <
            INPUT_KEY_0 0 0
            INPUT_KEY_1 0 1
        >;
    };

    chosen {
        zmk,kscan = &kscan0;
    };
};
```

Then use a normal ZMK keymap:

```dts
#include <behaviors.dtsi>
#include <dt-bindings/zmk/keys.h>

/ {
    keymap {
        compatible = "zmk,keymap";

        default_layer {
            bindings = <
                &kp A &kp B
            >;
        };
    };
};
```

## Kconfig

The driver enables automatically when a status-okay `zmk,kscan-input` node is
present and `KSCAN` is enabled. You can also enable it explicitly:

```conf
CONFIG_ZMK_KSCAN_INPUT=y
CONFIG_ZMK_KSCAN_INPUT_LOG_LEVEL_DBG=y
```

For `adc-keys`, the input driver must also be enabled if your board or shield
does not already select it:

```conf
CONFIG_INPUT_ADC_KEYS=y
```

## Properties

### Mappings

Each `mappings` entry has three cells:

```dts
<INPUT_KEY_0 0 0>
```

Those cells mean:

- `INPUT_KEY_0`: input event code from `input-event-codes.h`
- `0`: kscan row
- `0`: kscan column

The driver rejects invalid mapping tables at init:

- mapping length is not divisible by three
- no mappings are present
- an input code is larger than `UINT16_MAX`
- the same input code appears more than once
- the same row/column position appears more than once
- the referenced input device is missing or not ready

Unmapped input codes are ignored at runtime.

### Debouncing

Optional debouncing can be enabled with the `debounce-period-ms` property:

```dts
debounce-period-ms = <30>;
```

- Default: `0` (debouncing disabled)
- When enabled, changes are deferred until the complete mapped input state has
  remained unchanged for `debounce-period-ms` milliseconds.
- This suppresses contact bouncing and electrical noise, including a transient
  ADC ladder voltage that would otherwise be classified as another key.
- The period adds latency to both presses and releases.
- Recommended starting values: 20–50 ms depending on your sensor noise level.
- Set to `0` to disable debouncing and rely only on the underlying input driver's
  filtering.

For a one-key-at-a-time ADC resistor ladder, add this alongside debouncing:

```dts
require-idle-before-press;
```

It requires a stable all-released state before the adapter accepts a different
key. This prevents a slow release from being reported as another key even when
that intermediate voltage persists longer than the debounce period. Do not use
it for devices that need simultaneous keys, chords, or rollover.

## Example Shield

See `boards/shields/kscan_input_adc_example/` for a minimal `adc-keys` shield
and keymap. The ADC controller and channel are board-specific, so treat the
example as a wiring template and adjust `io-channels`, thresholds, and key codes
for your hardware.

## FAQ

**Does this bypass the ZMK keymap?**

No. It does the opposite: it turns input key events into kscan events so the
normal ZMK keymap, combos, hold-taps, layers, and other keymap features see
ordinary key positions.

**Does it debounce?**

Yes, optionally. Use the `debounce-period-ms` property to enable deferred,
device-wide debouncing. The adapter also suppresses repeated identical states.
The underlying input driver (e.g., `adc-keys`) may perform its own filtering as
well for multiple layers of noise rejection.

**Can one input code map to multiple positions?**

No. Duplicate input codes are rejected because the adapter needs a single
deterministic row/column target for each code.

**Can multiple keys be pressed at the same time?**

Yes. The driver tracks pressed state per mapping and does not impose a limit on
simultaneous active keys beyond the number of configured mappings.

## Troubleshooting

If no key events reach ZMK:

- Confirm the kscan node is selected with `chosen { zmk,kscan = &kscan0; };`.
- Confirm the input driver is enabled, for example `CONFIG_INPUT_ADC_KEYS=y`.
- Confirm the input device is ready and emits `INPUT_EV_KEY`, not only absolute
  or relative events.
- Confirm the emitted `zephyr,code` values match the `mappings` input codes.
- Temporarily enable `CONFIG_ZMK_KSCAN_INPUT_LOG_LEVEL_DBG=y` to see ignored,
  mapped, duplicate-suppressed, and debounce-filtered events.

If the firmware fails during device initialization, check the log for duplicate
input codes, duplicate row/column targets, or a not-ready input device.
