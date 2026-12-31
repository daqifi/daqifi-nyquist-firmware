![Nyquist Firmware: the firmware of every DAQiFi Nyquist](.github/images/readme-banner.webp)

# Nyquist Firmware

[![Release](https://img.shields.io/github/v/release/daqifi/daqifi-nyquist-firmware?style=flat-square&label=release&color=0083B7)](https://github.com/daqifi/daqifi-nyquist-firmware/releases/latest)
[![Microcontroller: PIC32MZ](https://img.shields.io/badge/MCU-PIC32MZ2048EFM144-0083B7?style=flat-square)](docs/MCU_REFERENCE.md)
[![License: BSL 1.1](https://img.shields.io/badge/license-BSL%201.1-0083B7?style=flat-square)](LICENSE)

**[Update your Nyquist](#update-your-nyquist)** · **[Commands](https://github.com/daqifi/daqifi-nyquist-firmware/wiki/01-SCPI-Interface)** · **[Build it](#build-it)** · **[Documentation](#documentation)** · **[Report a problem](https://github.com/daqifi/daqifi-nyquist-firmware/issues)** · **[daqifi.com](https://daqifi.com/)**

The firmware that runs on every [DAQiFi Nyquist](https://daqifi.com/) data acquisition device. It samples the inputs,
drives the outputs, and sends the data over USB, over WiFi or to an SD card. It runs on a PIC32MZ with FreeRTOS, and the
source is here for you to read, build and change for your own use.

## What it does

- **Streams over USB** at up to 15 kHz on one channel, or 4.9 kHz on each of 16 channels (Nyquist 1, Protocol Buffers).
- **Streams over WiFi** (TCP, 2.4 GHz), on your network or on one that the device makes itself.
- **Records to an SD card** (FAT32) with no computer connected, and splits long recordings into files.
- **Speaks SCPI**, the command language of lab instruments, over USB and WiFi.
- **Sends Protocol Buffers, CSV or JSON**, whichever suits your program.
- **Handles 16 digital terminals**: inputs, outputs, PWM, pulse counting and frequency.

## Devices

| Device | Analog inputs | Analog outputs |
| --- | --- | --- |
| **Nyquist 1** (NQ1) | 16, 12-bit (in the PIC32MZ) | |
| **Nyquist 2** (NQ2) | 24-bit (AD7173) | |
| **Nyquist 3** (NQ3) | 8, 18-bit (AD7609) | 8, 12-bit (DAC7718) |

[Board variants](docs/BOARD_VARIANTS.md) has the build configuration of each.

## Update your Nyquist

You don't have to build anything. Connect the Nyquist to a computer with USB and update it in the
[DAQiFi app](https://github.com/daqifi/daqifi-app). The [release notes](https://github.com/daqifi/daqifi-nyquist-firmware/releases)
say what changed.

**If the update can't find the device**, start its bootloader by hand:

1. Hold the user button for about 20 seconds, until the board resets.
2. Release the button when the LEDs light solid.
3. Hold the button again until the white LED blinks.

## Talk to it

Open the USB serial port of the Nyquist in any terminal and type a command:

```
*IDN?                 # Who are you?
SYST:POW:STAT 1       # Power up
SYST:STR:START 1000   # Stream at 1 kHz
SYST:STR:STOP         # Stop the stream
SYST:STR:STATS?       # Streaming statistics
SYST:LOG?             # Log messages
```

The [SCPI reference](https://github.com/daqifi/daqifi-nyquist-firmware/wiki/01-SCPI-Interface) has every command. From your own code, use
[DAQiFi Core](https://github.com/daqifi/daqifi-core) for .NET or
[DAQiFi Python](https://github.com/daqifi/daqifi-python-core).

> **While it streams over USB, read all the time.** The computer has to read the port at least once every millisecond.
> If it waits longer at a high rate, samples are lost.

## Build it

You need:

- [MPLAB X IDE](https://www.microchip.com/mplab/mplab-x-ide) 6.25 or newer
- the [XC32 compiler](https://www.microchip.com/xc32) 4.60
- [Harmony Configurator](https://www.microchip.com/mplab/mplab-harmony) (MHC), to generate code
- a PICkit 4 or a compatible programmer

### From MPLAB X IDE

1. Open the project `firmware/daqifi.X`
2. Select configuration: **default** (NQ1) or **Nq3**
3. Build (F11)

### From Command Line (WSL/Linux)

```bash
cd firmware/daqifi.X

# Build default (NQ1) configuration
"/mnt/c/Program Files/Microchip/MPLABX/v6.30/gnuBins/GnuWin32/bin/make.exe" \
  -f nbproject/Makefile-default.mk CONF=default build -j4

# Output: dist/default/production/daqifi.X.production.hex
```

### Building for Bootloader

Include `old_hv2_bootld.ld` linker script in Project Properties, then flash bootloader first (`bootloader/firmware/usb_bootloader.X`), followed by firmware with the [DAQiFi app](https://github.com/daqifi/daqifi-app) on a computer.

### Program it with a PICkit 4

```bash
"/mnt/c/Program Files/Microchip/MPLABX/v6.30/mplab_platform/mplab_ipe/ipecmd.exe" \
  -TPPK4 -P32MZ2048EFM144 -M \
  -F"dist/default/production/daqifi.X.production.hex" -OL
```

## Find your way in the code

```
firmware/
  daqifi.X/              # MPLAB X project
  src/
    HAL/                 # Hardware abstraction (ADC, DAC, DIO, power, UI)
    services/            # Communication (USB CDC, WiFi, SD, SCPI, streaming)
    state/               # Board configuration, runtime configuration, data structures
    Util/                # Pools, buffers, logging, formatters
    config/default/      # Harmony-generated drivers and configuration
bootloader/              # USB bootloader project
```

### Memory Architecture

| Region | Size | Purpose |
|--------|-----:|---------|
| Streaming Pool | 194 KB | USB/WiFi/SD circular buffers, encoder, sample pool |
| Coherent Pool | 124 KB | SD/USB/WiFi DMA write buffers (auto-balanced) |
| FreeRTOS Heap | 75 KB | Task stacks, queues, mutexes |

All DMA buffers are auto-balanced at each stream start based on active interfaces.

## Documentation

| To | Read |
| --- | --- |
| Send a command | [SCPI reference](https://github.com/daqifi/daqifi-nyquist-firmware/wiki/01-SCPI-Interface) |
| Understand the sampling and streaming | [Streaming and ADC](docs/STREAMING_AND_ADC.md) |
| See the highest rates over USB | [Nyquist 1 performance](docs/NYQUIST1_PERFORMANCE_SPEC.md) |
| Work on the SD card | [SD subsystem](docs/SD_SUBSYSTEM.md) |
| Change the build | [Build and toolchain](docs/BUILD_AND_TOOLCHAIN.md) |
| Make a release | [Release process](docs/RELEASE_PROCESS.md) |
| Work with an AI agent | [CLAUDE.md](CLAUDE.md) |

## License

The firmware is source-available under the [Business Source License 1.1](LICENSE). Personal, educational and
non-production evaluation use is allowed. Each version changes to the Apache License 2.0 after four years. For another
use, write to [info@daqifi.com](mailto:info@daqifi.com).

## The DAQiFi family

| Project | What it is |
| --- | --- |
| [DAQiFi App](https://github.com/daqifi/daqifi-app) | See, record and analyze live signals on Windows, macOS, Linux, Android and iOS |
| [DAQiFi Live](https://github.com/daqifi/daqifi-live) | The same signals in a web page, with nothing to install: [live.daqifi.com](https://live.daqifi.com/) |
| [DAQiFi Monitor](https://github.com/daqifi/daqifi-monitor) | Long recordings on the device, collected for you and readable from anywhere (beta) |
| [DAQiFi Core](https://github.com/daqifi/daqifi-core) | The .NET SDK, and an MCP server for AI assistants |
| [DAQiFi Python](https://github.com/daqifi/daqifi-python-core) | The Python library, with notebooks, Home Assistant and Node-RED |
| [DAQiFi for LabVIEW](https://github.com/daqifi/daqifi-labview) | A module for the Python Node, and VIs |
| [DAQiFi for MATLAB](https://github.com/daqifi/daqifi-matlab) | A MATLAB package to read, record and stream, and to open recordings (beta) |
| **Nyquist Firmware** (this repository) | The firmware that runs on every Nyquist |
| [Nyquist Hardware](https://github.com/daqifi/daqifi-nyquist-hardware) | Open schematics |

---

Made by [DAQiFi](https://daqifi.com/) · [Contact](https://daqifi.com/contact-us/) · [Business Source License 1.1](LICENSE)
