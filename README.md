# piedisplay

pie-gpud is the display and GPU daemon of PIE. It serves the Mach services
`com.blueberrypieos.system.gpud.display` and
`com.blueberrypieos.system.gpud.gpu`. The package ships pie-gpud,
pie-gpuctl and the launchd job
`/System/Library/LaunchDaemons/com.blueberrypieos.system.gpud.plist`.

The built-in display backends are rkvop for the RK3566 VOP2 planes, sunxide
for the H700 DE33 planes, and the console copy display. A board that boots
without a console has nothing to copy, so its display service stays
unavailable until a driver provides a display. Without a driver, the GPU
service reports the GPU unavailable.

    pie-gpud run [--disable-display] [--disable-gpu]
    pie-gpud selftest-shutdown
    pie-gpud driver list
    pie-gpud driver NAME COMMAND [ARGUMENTS]

Build and install:

    make O=OBJDIR PIE_SDK=SDKROOT DESTDIR=ROOT install

piedisplay-tests ships the test clients pie-gpud-displaytest,
pie-gpud-gputest and gpud-planes, with their fixtures.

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

The display choice is sunxide, then rkvop, then the display driver's
displays, then the console copy. The GPU driver names its GPU, the GPU
capabilities and the PIEGfx target the GPU uses. Without a GPU driver the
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

`pie-gpud driver list` prints each bundle with its driver name, roles and
priority, and whether it loads. It opens no device and needs no lock.
`pie-gpud driver NAME COMMAND` hands a command to the driver named NAME. It
takes the lock `/var/run/pie-gpud/lock`, which `pie-gpud run` also holds.
It exits with 75 when the lock is held or the pie-gpud job is loaded.
`pie-gpud run` waits up to 30 seconds for the lock, then exits for launchd
to start it again. It does the same when PIEGfx reports a device busy.
`pie-gpud selftest-shutdown` and `pie-gpud selftest-queue` test the
daemon's own signal handling and interrupt queue.

`pie/gpud_driver.h` defines the driver table. `pie/gpud_platform.h`
declares the calls a driver may make into pie-gpud. Only those symbols
are exported. piedisplay-dev ships both headers and the link stub. A
driver package depends on `pie-gpud-driver-abi-1`, which piedisplay
provides.

`pie/gpud_client_death.h` lets a client notice that its service session
died. piedisplay-dev ships it too.

piedisplay-dev also installs `/usr/share/piedisplay/check-symbols.py` and
its probe `symbol-clash.c`. A driver build runs the check to show that its
bundles define no libSystem symbols.

piedisplay is BSD-2-Clause. The protocol, driver and client headers in
include/pie are MIT.
