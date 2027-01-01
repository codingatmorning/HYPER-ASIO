# HYPER-ASIO

A Windows ASIO driver built for one thing: the shortest possible time between a host's callback and
the converter. It offers buffer sizes from **1 sample** and commits each block a **fraction of a
sample** (0.1 by default) before the hardware reads it.

> **Status:** tested against simulated hardware and under Wine, not yet confirmed on a real Windows
> machine. The first version did not find the devices of a real PC; this one reaches them in a second
> way as well. See [What has been tested](#what-has-been-tested).

## How a 0.1-sample buffer works

ASIO describes buffer sizes as whole numbers, so one sample is the smallest block a host can ask for.
But the block size is only part of the latency. The rest is how long finished audio waits before the
hardware picks it up, and that part has no such limit. Here it is called the **lead**.

A normal driver fills one half of a double buffer while the hardware plays the other, so audio waits
at least a full buffer. HYPER-ASIO works differently:

1. It maps the sound card's DMA buffer and position register into the driver (WaveRT), so there is
   no kernel call, mixer or resampler in between.
2. It reads the position register continuously and predicts when each sample will be fetched, in
   simulation to about 1/200 of a sample.
3. It calls the host at the last possible moment and writes the result straight into the DMA buffer,
   just in front of the hardware.

At 48 kHz a lead of 0.1 samples is 2 µs. Everything the host computes has to fit into the lead, so a
callback that needs longer makes the lead grow, unless you turn that off.

### Two ways to a device

| | Directly | Through Windows |
|---|---|---|
| Works with | Sound hardware that can share its buffer and that nothing else is using | Every device in the Windows sound settings, such as USB and Bluetooth headsets |
| How | As described above | Windows passes the audio on in periods. In exclusive mode they are as short as the device allows, often 3 ms. If that does not work, the audio goes through the Windows mixer |
| Delay, in and out together | 1 to 3 ms, mostly in the converters | About 10 ms in exclusive mode, 12 ms through a mixer with short periods, 40 to 70 ms through others |

These figures are for 48 kHz. Those for direct access are an estimate, the others were measured with
simulated devices. **Test** shows yours.

The lists in the control panel contain both; the second kind ends in "through Windows". The same device
can appear in both ways.

**Automatic** takes the devices that are the default in Windows: directly if they allow it and are free,
through Windows if not. If a direct device opens but does not work, the driver changes to the other way by
itself. A device you chose by name is never replaced; you get an error instead.

The host can still use 1-sample buffers through Windows, but the periods then make up nearly all of the
delay.

### What limits it in practice

- **The hardware.** Controllers read ahead into a FIFO, and some report their position in steps of
  several samples. The driver accounts for both, but cannot remove them. Converters typically add
  another 10 to 40 samples. The test in the control panel shows the total for your device.
- **Windows.** An interrupt that takes the audio core for 50 µs costs more than two samples at
  48 kHz. This, rather than the driver's own overhead, decides how low you can go.
- **One CPU core.** Reacting within a microsecond means never sleeping. With small blocks, one core
  runs at 100 % while audio is playing.
- **The host.** At 1 sample and 48 kHz it is called 48,000 times a second. Many hosts are not built
  for that; if one struggles, try 8 or 16 samples.

Higher sample rates help: one sample at 192 kHz is 5.2 µs instead of 20.8 µs.

## Build

Requires CMake 3.20 and a C++20 compiler. The Steinberg ASIO SDK is not needed.

On Windows with Visual Studio (not tried yet, see below):

```bash
cmake -B build -A x64
cmake --build build --config Release
```

On Linux with MinGW-w64 (`g++-mingw-w64-x86-64`):

```bash
cmake -B build-win -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64.cmake
cmake --build build-win
```

Add `-DHYPERASIO_ARCH=i686` for the 32-bit driver that 32-bit hosts need. `-DHYPERASIO_NATIVE=ON`
optimizes for the CPU of the build machine.

## Install

Keep `hyperasio.dll` and `hyperasio-panel.exe` together in a folder where they can stay. Start
`hyperasio-panel.exe` and press **Install**. Windows asks for administrator rights, because ASIO hosts
look for drivers in a protected part of the registry. **HYPER-ASIO** then appears in the driver list of
your ASIO programs.

The same button removes the driver again. Without the panel, `regsvr32 hyperasio.dll` and
`regsvr32 /u hyperasio.dll` do the same from an administrator prompt.

While the driver uses a device directly or in exclusive mode, other programs cannot play through it.

### If a device is missing

- Devices that Windows itself does not show, or shows as disabled, are not available here either. Check the
  Windows sound settings first.
- If recording fails, allow desktop apps to use the microphone in the Windows privacy settings.
- A 64-bit driver is visible only to 64-bit programs.
- **Copy report** in the control panel puts a description of all audio devices into the clipboard, with the
  reason why each can or cannot be used directly. Paste it into a bug report. Serial numbers of USB devices
  are left out.

## Control panel

Open `hyperasio-panel.exe`, or use the ASIO settings button of your audio program.

| | |
|---|---|
| **Output**, **Input** | The devices to use. By default the ones that are the default in Windows |
| **Sample rate** | What the chosen devices support. Programs may pick another one |
| **Buffer size** | 1 sample by default, up to 4096 |
| **Safety margin** | How early a buffer is handed to the hardware, as a fraction of it: the lead described above |
| **Raise the margin automatically** | Three dropouts within a second add slightly more margin than the mildest of them needed, up to the limit. A single one changes nothing. Turned off, the margin stays and dropouts remain audible |
| **Audio core** | The CPU the audio thread runs on |
| **Let it sleep** | Saves power when buffers are several milliseconds long. No effect on small ones |
| **Test** | Plays silence with the settings as shown, applied or not, and reports delay and dropouts |
| **Copy report** | Copies a description of the audio devices, for finding out why one is missing |

There is little reason to raise the buffer size: it adds its full length to the delay, while the margin
adds only what is needed. It helps with programs that cannot handle tens of thousands of callbacks a
second. Programs with a buffer setting of their own use that one.

**Apply** works while a program is playing. The driver asks the program to restart its audio, and the
panel says so if the program does not. While a program uses the driver, the panel shows its delay and
dropouts.

**Turn your speakers down before the first test on a new device.** The test itself plays silence.

### Command line

`hyperasioctl` does the same without a window:

```bash
hyperasioctl list
```

```bash
hyperasioctl report
```

```bash
hyperasioctl test 1 48000
```

```bash
hyperasioctl set PreferredBuffer 8
```

Settings are stored in `HKEY_CURRENT_USER\Software\HYPER-ASIO`. An environment variable such as
`HYPERASIO_LEAD` overrides the stored value. Values that are out of range are ignored.

| Name | Default | Meaning |
|---|---|---|
| `RenderDevice` | Windows default | Output device: its name, part of it, or `none` |
| `CaptureDevice` | Windows default | Input device: its name, part of it, or `none` |
| `SampleRate` | 48000 | Rate until the host chooses one |
| `PreferredBuffer` | 1 | Buffer size suggested to the host (1 to 4096) |
| `Lead` | 0.1 | Safety margin, as a fraction of the buffer (0 to 4) |
| `Adaptive` | 1 | Raise the margin automatically |
| `MaxLead` | 64 | Limit for that, in samples |
| `Core` | -1 | CPU for the audio thread; -1 picks one |
| `AllowSleep` | 1 | Sleep between buffers that are several milliseconds long |
| `Backend` | `auto` | `wavert` uses direct access only, `windows` only the other way, `sim` a simulated loopback device |

Hosts can read and set the margin directly through `future()`; see
[`hyper_ext.h`](include/hyperasio/hyper_ext.h).

## Optimizations

For direct access, where they count:

- No system calls, locks, allocations or virtual calls between input and output
- Output is taken the moment the callback returns, not at the next buffer switch
- One copy, straight between the host's buffers and the DMA buffer; hosts get the hardware's own
  sample format
- One store per frame for the common frame sizes, followed by a store fence, so samples do not linger
  in the CPU's write buffers
- Time comes from the CPU's cycle counter
- The audio thread has time-critical priority, its own performance core and no power throttling
- Memory is locked and touched in advance; denormals are flushed to zero
- Housekeeping happens only while no block is due

## What has been tested

Tests run the same engine code against a simulated sound card, partly on a virtual clock that makes
timing exact and repeatable:

| | Result |
|---|---|
| Output only, 1-sample block | committed 0.100 samples before the fetch |
| Input to output, 1-sample block, ideal hardware | 2 samples |
| 144 combinations of block size, FIFO, position step and counter type | no sample lost or repeated |
| Input and output clocks 500 ppm apart | corrected, no late block |
| Periods from Windows, arriving up to 0.4 ms late | no sample lost or repeated after the first second |

The driver DLL was also registered, loaded and streamed under Wine, including by PortAudio built with
Steinberg's SDK. Direct access passed against a fake kernel driver, and access through Windows against a
fake audio service that enforces the rules of exclusive mode. Shared mode also ran against Wine's own
audio service, with a playback device looped back to a recording device. Both were found and the signal
came back. At 48 kHz nearly all runs lost between 0 and 100 samples. One lost 17 %: the driver judges how
regular a device is in a short trial before each start, and does not correct that while playing. Starting
again helps. At other rates losses could not be counted, because the conversion changes the samples.

In exclusive mode against the fake service, about half of the one-second runs had a dropout of one or more
periods. Threads under Wine often wake up later than the 1 ms the driver keeps in reserve. Whether real
Windows does better has not been measured.

A test operates the control panel's real window: choosing devices, typing sizes, invalid input, applying,
and the test button. Installing, opening the panel from a host and changing the buffer size during
playback were also tried with separate programs under Wine.

`latency_bench` on a shared 4-core cloud VM, where the hypervisor often pauses the CPU:

| Block | Rate | Adaptive | Lead | Round trip | Input to output committed | Late blocks |
|---|---|---|---|---|---|---|
| 1 | 48 kHz | off | 0.10 | 2 samples, 42 µs | 0.09 µs | 1.0 % |
| 1 | 192 kHz | off | 0.10 | 2 samples, 10 µs | 0.05 µs | 3.3 % |
| 1 | 48 kHz | on | 8.0 | 10 samples, 208 µs | 0.07 µs | 0.09 % |
| 1 | 192 kHz | on | 25.6 | 27 samples, 141 µs | 0.07 µs | 0.09 % |

These use simulated hardware, so they leave out FIFO and converters. Late blocks are audible clicks:
on this VM no setting was free of them. A real PC should do better, but that has not been measured.

**Not tested:** real sound cards, real Windows, exclusive mode on anything but the fake service, Visual
Studio, and running the 32-bit build (it compiles).

To run the tests on Linux:

```bash
cmake -B build && cmake --build build && ctest --test-dir build
```

They need at least four idle cores, because the real-time tests spin on fixed ones.

## Layout

| Path | Contents |
|---|---|
| `include/hyperasio` | ASIO binary interface, extensions |
| `src/core` | Engine, position model, copy routines |
| `src/device` | Direct access (WaveRT), access through Windows (WASAPI), the choice between them, the simulated device |
| `src/driver` | ASIO interface, COM server, settings |
| `src/panel` | Control panel |
| `src/platform` | Thread priority, affinity, memory locking |
| `tools`, `tests`, `bench` | `hyperasioctl`, tests, benchmark |

## License

Copyright (c) 2026 codingatmorning. All rights reserved. See [`LICENSE`](LICENSE).

ASIO is a trademark and software of Steinberg Media Technologies GmbH. This project is not affiliated
with Steinberg and contains none of its code. Binaries built with MinGW-w64 contain parts of its runtime
and of GCC's, which come with licenses of their own.
