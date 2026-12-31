# piedisplay

pie-gpud is the display and GPU daemon of PIE. It serves the Mach services
`com.blueberrypieos.system.gpud.display` and
`com.blueberrypieos.system.gpud.gpu`. The package ships pie-gpud,
pie-gpuctl and the launchd job
`/System/Library/LaunchDaemons/com.blueberrypieos.system.gpud.plist`.

The built-in display backends include rkvop for RK3566 VOP2 and one
backend for H700 DE33 and the MT8189 overlay unit. It reports sunxide on
the RG40XX H and mtkovl on the MT8189. Both use the boot display mode.
The MT8189 has a primary plane, two overlays and a plane for the HUD.

The console copy display needs a console at boot. Without one, the
display service waits for a driver to provide a display.

    pie-gpud run [--disable-display] [--disable-gpu]
    pie-gpud selftest-shutdown
    pie-gpud driver list
    pie-gpud driver NAME COMMAND [ARGUMENTS]

Build and install:

    make O=OBJDIR PIE_SDK=SDKROOT DESTDIR=ROOT install

Build with piegfx-dev 8 or later. Adreno on SM8250 and the MT8189
overlay unit need piegfx 8. On other boards piegfx 4 or later works.
Upgrade the two packages in either order on those boards.

piedisplay-tests ships the test clients pie-gpud-displaytest,
pie-gpud-gputest and gpud-planes, with their fixtures. On Mali,
pie-gpud-gputest reads the GPU product to select the job layout.
Valhall jobs are 128 bytes apart. Earlier GPUs keep the 64-byte spacing.

## Display authorization

At startup only root can acquire the display. Root can select one
process for the login session.

    pie-gpuctl authorize PID

pie-gpud records the PID of that running process. For a non-root
caller, `ACQUIRE` requires membership in `video` and that PID. Otherwise
it returns `EACCES`. The first successful `ACQUIRE` also records the
process's PID version from its audit token, so a later `ACQUIRE` must
come from the same process image. The login manager authorizes its
session leader before the leader execs the compositor, and clears the
authorization before it reaps the leader.

`pie-gpuctl authorize 0` clears the authorization. Clearing or replacing
it leaves the current session active. Root can still acquire a free
display. The GPU service remains available to root and members of `video`.

Clients can include `<pie/gpud_display.h>` from piedisplay-dev and call
`gpud_display_authorize(pid_t pid)`. It sends `AUTHORIZE` to the display
service and returns zero on success, a positive display result on
refusal or a negative errno on a local error.

## GPU clock, GPU memory and display mode

    pie-gpuctl gpu clock [auto|MHZ]
    pie-gpuctl display mode [OUTPUT] [WxH@HZ|auto]

Without a value each command prints the saved value, the current rate or
mode and the choices. Any user can read them. Only root can set a value.
pie-gpud checks the caller and returns `EPERM` to others.

The GPU clock choices are the rates the GPU driver offers at the current
voltage. `auto` keeps the driver's default rate. pie-gpud changes the rate
when no GPU session has unfinished jobs. pie-gpuctl retries for five
seconds while the GPU is busy.

Each output has its own display mode. OUTPUT is the output name, such as
`HDMI-A-1`. It may be left out when one output is connected. The mode must
be offered by that output. pie-gpud then marks it as the preferred mode of
the output, and the next display owner starts in that mode. pie-gpuctl
restarts the login session when the running session uses another mode.
Its applications close. The mode list and the saved modes come from the
display service operation `MODE_GET`, which any user may send. It returns
no EDID.

### GPU memory

    pie-gpuctl gpu memory [total|program|buffer [auto|SIZE]]

There are three limits. `total` is what all programs share. `program` is the
most one program may use. `buffer` is the largest single buffer. Without a
value the command prints all three with the saved value, the value in force,
the range this device allows and the memory in use. Any user can read them.
Only root can set a value. SIZE is a number with `M` or `G`, such as `256M`
or `2G`. `auto` picks the value from the RAM size:

| RAM | total | program | buffer |
| --- | --- | --- | --- |
| 1 GB | 256M | 192M | 160M |
| 2 GB | 512M | 384M | 192M |
| 4 GB | 1G | 768M | 256M |
| 8 GB and more | 2G | 1536M | 256M |

The total can be up to half of the RAM and at most 4G. Part of it is kept
for the display. One program can use up to a quarter of the RAM, which is the
most pieosurface gives one program. One buffer can have 256M, the largest
surface. A buffer limit must fit in the program limit, and the program limit
in the total. pie-gpud refuses a value that breaks a rule, and pie-gpuctl
prints the reason. Nothing is saved then.

A new value is in force at once. Vulkan programs read the limits when they
start, so restart them to use a larger one. A lower limit also applies to the
next allocation of a running program. Memory in use is not taken away.

If the GPU driver refuses a new total, the limits stay as they were.
Limits for a class in `/etc/pie/gpud.conf` can reduce the program and buffer
limits for that class.

A saved value that this device does not allow stays in the file, for example
after the card moves to a device with less RAM. The automatic value is used
instead and pie-gpuctl says so.

pie-gpud keeps the values in `/etc/pie/gpud-settings.conf` and reads it at
start. `auto` removes a value. pie-gpud ignores the file unless it is a
regular file owned by root and not writable by group or others.

    gpu-clock = 500000000
    gpu-memory-total = 1024M
    gpu-memory-program = 512M
    display-mode HDMI-A-1 = 1280x720@60

## Surface formats and layouts

A client imports an IOSurface with its size, DRM format, format modifier and
the offset and pitch of each plane. pie-gpud checks these against the surface
and the format table of IOSurface.framework. Each display plane lists the
pairs of format and modifier it can show. pie-gpud refuses other buffers.

`GPUD_DISPLAY_CAP_LAYOUTS` in the reply to `HELLO` means that the display
driver takes buffers with several planes and format modifiers. For a Y'CbCr
buffer the client sets the matrix and the range in the flags of the plane in
`ATOMIC`. The matrix is BT.601, BT.709 or BT.2020, and the default is BT.709
with limited range. The built-in backends show linear buffers with one plane.

## Drivers

pie-gpud loads display and GPU drivers from
`/usr/lib/pie-gpud/drivers/*.bundle`, in name order. A driver is a Mach-O
bundle linked with `-bundle -bundle_loader` against
`/usr/lib/pie-gpud/pie-gpud-link`. It exports `gpud_driver_entry`, which
returns a `struct gpud_driver` for the ABI version it is asked for.

A driver declares the roles it can fill, display and GPU, and a priority.
pie-gpud asks each driver's probe about each role it declares. For each
role it picks the accepting driver with the highest priority, and name
order breaks ties. Drivers shipped with PIE use priority 0. A vendor driver
uses a higher priority to replace one of them. So the display and the GPU
may come from different bundles, or from one. pie-gpud logs
`display driver NAME loaded from PATH` and
`gpu driver NAME loaded from PATH`, or `driver none` with the reason.
Drivers that fill no role are not started.

On SM8250 the GPU driver can use the Adreno target for power, page
tables, the zap shader and fault reports. If PIEGfx keeps Adreno off
after pie-gpud is killed during a job, the next service logs this once
and runs without a GPU until the board restarts.

A stop waits up to 5 seconds before pie-gpud kills itself. While the
Adreno has power it waits up to 15 seconds, so that the driver can end a
job that hangs. The time counts from the first signal. When the stop has
ended, the log says that it had 15 seconds.
The launchd job allows 20 seconds before launchd kills the service, also
at a reboot. The key needs init 10; earlier versions ignore it.

The display choice is sunxide or mtkovl, then rkvop, then the display
driver's displays, then the console copy. The GPU driver names its GPU,
its capabilities and the PIEGfx target it uses. Without a GPU driver the
GPU service reports that no GPU is available. A driver that fails to start
is stopped, and each of its roles falls back to the next accepting driver,
or to running without one. pie-gpud counts each start that calls into a
driver, and clears the count once the GPU has finished initialising and
the run has lasted 60 seconds. After three counted starts, pie-gpud starts
without drivers and logs the bundle files active in those starts. A space,
a percent sign and each byte outside printable ASCII in a file name is
written as `%XX`.
Installing or removing a driver package lets it try them again, and so does
a run without drivers that lasts 60 seconds. piedisplay has a dpkg trigger on
`/usr/lib/pie-gpud/drivers`. It clears the count, and restarts pie-gpud
when PIEGfx is loaded.

When a session ends, PIEGfx checks that the console is back before it gives
the display up. On a Raspberry Pi with the console still on screen, pie-gpud
asks up to three more times when that check fails, that is when PIEGfx answers
NotReady. If the last answer is still NotReady, pie-gpud ends and launchd
starts it again. Programs that use the GPU lose their connection then. In the
first minute, while the start is still counted, pie-gpud does not end this
way. It goes on without a display, and the GPU service stays.

`pie-gpud driver list` prints each bundle with its driver name, roles and
priority, and whether it loads. It opens no device and needs no lock.
`pie-gpud driver NAME COMMAND` hands a command to the driver named NAME. It
takes the lock `/var/run/pie-gpud/lock`, which `pie-gpud run` also holds.
It exits with 75 when the lock is held or the pie-gpud job is loaded.
`pie-gpud run` waits up to 30 seconds for the lock, then exits for launchd
to start it again. It does the same when PIEGfx reports a device busy. On a
machine where PIEGfx is not loaded, it waits until it is.
`pie-gpud selftest-shutdown` and `pie-gpud selftest-queue` test the
daemon's own signal handling and interrupt queue.

`pie/gpud_driver.h` defines the driver table. `pie/gpud_platform.h`
declares the calls a driver may make into pie-gpud. Only those symbols
are exported. A display driver that sets minor version 2 gets buffers with
several planes and reads their layout with `gpud_surface_layout`. Drivers
with a smaller minor version get linear buffers with one plane.
piedisplay-dev ships both headers and the link stub. A
driver package depends on `pie-gpud-driver-abi-1`, which piedisplay
provides.

`pie/gpud_client_death.h` lets a client notice that its service session
died. piedisplay-dev ships it too.

piedisplay-dev also installs `/usr/share/piedisplay/check-symbols.py` and
its probe `symbol-clash.c`. A driver build runs the check to show that its
bundles define no libSystem symbols.

piedisplay is BSD-2-Clause. The protocol, driver and client headers in
include/pie are MIT.
