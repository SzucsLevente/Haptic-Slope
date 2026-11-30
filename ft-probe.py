#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
ft-probe: experiment with the Force Touch trackpad haptics of a
MacBookPro12,1 (Early 2015 13") from Linux userspace.

It temporarily unbinds the kernel trackpad driver (bcm5974 or
bcm5974_haptic) from the trackpad USB interface, talks to the trackpad
directly, then hands it back to the kernel. The keyboard is not touched.

The protocol bytes come from the reverse-engineered Magic Trackpad 2
protocol (same Force Touch generation):
  * host-click mode:  HID SET_REPORT, Feature, report 0x21, data [0x21, on]
    -> the firmware stops clicking/vibrating by itself, the host decides
  * actuator pulse:   Output report 0x53, 14 bytes
    [0x53, 0x01, STRENGTH, 0x78, 0x02, SHARP, 0x24, 0x30, 0x06, 0x01,
     DEEP, 0x18, 0x48, 0x12]
Whether the internal MacBook trackpad accepts the same reports is exactly
what this tool is for.

Everything it changes is volatile: a reboot (or `restore`) puts the
trackpad back into its factory behaviour.

Usage (as root):
  ft-probe.py info                 # interfaces, HID report IDs, feature reports
  ft-probe.py watch                # live pressure / button readout (firmware mode)
  ft-probe.py watch --host-click   # same, with firmware clicking disabled
  ft-probe.py buzz                 # host-click on + a few actuator pulses
  ft-probe.py restore              # force factory mode + rebind kernel driver
"""

import argparse
import struct
import sys
import time

try:
    import usb.core
    import usb.util
except ImportError:
    sys.exit("pyusb missing: install python3-usb (Debian/Ubuntu), "
             "python3-pyusb (Fedora) or python-pyusb (Arch)")

APPLE = 0x05AC
# MacBookPro12,1 trackpad (wellspring9) ANSI / ISO / JIS
FORCE_TOUCH_PIDS = (0x0272, 0x0273, 0x0274)

# wellspring9 ("TYPE4") data layout, from drivers/input/mouse/bcm5974.c
TP_EP = 0x83
TP_HEADER = 23 * 2
TP_DELTA = 1 * 2
TP_FSIZE = 15 * 2
TP_BUTTON = 31
TP_DATALEN = TP_HEADER + 16 * TP_FSIZE
F_TOUCH_MAJOR = 8 * 2
F_PRESSURE = 12 * 2

REQ_GET_REPORT = 0x01
REQ_SET_REPORT = 0x09
RT_IN = 0xA1    # device-to-host, class, interface
RT_OUT = 0x21   # host-to-device, class, interface
TYPE_INPUT, TYPE_OUTPUT, TYPE_FEATURE = 1, 2, 3

MODE_REPORT = 0x02        # wellspring (multitouch) mode switch
HOST_CLICK_REPORT = 0x21  # firmware click vs host click
HAPTIC_REPORT = 0x53      # actuator pulse

VIB_DOWN = [0x53, 0x01, 0x17, 0x78, 0x02, 0x06, 0x24, 0x30, 0x06, 0x01,
            0x06, 0x18, 0x48, 0x12]
VIB_UP = [0x53, 0x01, 0x14, 0x78, 0x02, 0x00, 0x24, 0x30, 0x06, 0x01,
          0x00, 0x18, 0x48, 0x12]


def hexs(data):
    return " ".join(f"{b:02x}" for b in data)


def num(s):
    return int(s, 0)


class Trackpad:
    def __init__(self, pid=None):
        pids = (pid,) if pid else FORCE_TOUCH_PIDS
        self.dev = usb.core.find(idVendor=APPLE,
                                 custom_match=lambda d: d.idProduct in pids)
        if self.dev is None:
            sys.exit("No MacBookPro12,1 Force Touch trackpad found "
                     "(05ac:0272/0273/0274). Use --pid to override.")
        self.cfg = self.dev.get_active_configuration()
        self.intf = self._find_tp_interface()
        self.ifnum = self.intf.bInterfaceNumber
        self.out_ep = None
        for ep in self.intf:
            if (usb.util.endpoint_direction(ep.bEndpointAddress) == usb.util.ENDPOINT_OUT
                    and usb.util.endpoint_type(ep.bmAttributes) == usb.util.ENDPOINT_TYPE_INTR):
                self.out_ep = ep.bEndpointAddress
        self.detached = False
        self.host_click = False

    def _find_tp_interface(self):
        for intf in self.cfg:
            if any(ep.bEndpointAddress == TP_EP for ep in intf):
                return intf
        for intf in self.cfg:
            if intf.bInterfaceClass == 3 and intf.bInterfaceProtocol == 2:
                return intf
        sys.exit("Trackpad interface not found")

    # --- driver handling -------------------------------------------------
    def grab(self):
        if self.dev.is_kernel_driver_active(self.ifnum):
            print(f"[i] unbinding kernel driver from interface {self.ifnum} "
                  "(trackpad pauses until we finish)")
            self.dev.detach_kernel_driver(self.ifnum)
            self.detached = True
        usb.util.claim_interface(self.dev, self.ifnum)

    def release(self, restore=True):
        if restore:
            if self.host_click or restore == "force":
                try:
                    self.set_host_click(False)
                except usb.core.USBError as e:
                    print(f"[!] could not disable host-click: {e}")
            try:
                self.set_wellspring(False)
            except usb.core.USBError:
                pass
        try:
            usb.util.release_interface(self.dev, self.ifnum)
        except usb.core.USBError:
            pass
        if self.detached or restore == "force":
            try:
                self.dev.attach_kernel_driver(self.ifnum)
                print("[i] kernel trackpad driver re-attached")
            except usb.core.USBError as e:
                print(f"[!] re-attach failed ({e}); run: "
                      "sudo modprobe -r bcm5974 && sudo modprobe bcm5974 "
                      "(or bcm5974_haptic)")

    # --- HID requests ----------------------------------------------------
    def get_report(self, rtype, rid, length):
        return bytes(self.dev.ctrl_transfer(RT_IN, REQ_GET_REPORT,
                                            (rtype << 8) | rid, self.ifnum,
                                            length, timeout=1000))

    def set_report(self, rtype, rid, data):
        return self.dev.ctrl_transfer(RT_OUT, REQ_SET_REPORT,
                                      (rtype << 8) | rid, self.ifnum,
                                      bytes(data), timeout=1000)

    def report_descriptor(self):
        return bytes(self.dev.ctrl_transfer(0x81, 0x06, 0x2200, self.ifnum,
                                            4096, timeout=1000))

    def set_wellspring(self, on):
        data = bytearray(self.get_report(TYPE_FEATURE, MODE_REPORT, 2))
        data[1] = 0x01 if on else 0x00
        self.set_report(TYPE_FEATURE, MODE_REPORT, data)

    def set_host_click(self, on):
        self.set_report(TYPE_FEATURE, HOST_CLICK_REPORT,
                        [HOST_CLICK_REPORT, 0x01 if on else 0x00])
        self.host_click = on

    def pulse(self, data, via="auto"):
        if via == "auto":
            via = "ep" if self.out_ep else "output"
        if via == "ep":
            if not self.out_ep:
                raise RuntimeError("interface has no interrupt OUT endpoint")
            self.dev.write(self.out_ep, bytes(data), timeout=1000)
        elif via == "output":
            self.set_report(TYPE_OUTPUT, data[0], data)
        elif via == "feature":
            self.set_report(TYPE_FEATURE, data[0], data)
        return via


def parse_hid_descriptor(desc):
    """Return {(type, report_id): bits} for Input/Output/Feature reports."""
    reports = {}
    size = count = rid = 0
    i = 0
    while i < len(desc):
        b = desc[i]
        if b == 0xFE:                      # long item
            i += 3 + desc[i + 1]
            continue
        n = (0, 1, 2, 4)[b & 3]
        val = int.from_bytes(desc[i + 1:i + 1 + n], "little")
        typ, tag = (b >> 2) & 3, (b >> 4) & 0xF
        if typ == 1:                       # global
            if tag == 7:
                size = val
            elif tag == 8:
                rid = val
            elif tag == 9:
                count = val
        elif typ == 0 and tag in (8, 9, 0xB):   # main: input/output/feature
            kind = {8: "Input", 9: "Output", 0xB: "Feature"}[tag]
            reports[(kind, rid)] = reports.get((kind, rid), 0) + size * count
        i += 1 + n
    return reports


def cmd_info(tp, args):
    d = tp.dev
    print(f"Device 05ac:{d.idProduct:04x}  bcdDevice {d.bcdDevice:04x}")
    for intf in tp.cfg:
        eps = ", ".join(
            f"0x{ep.bEndpointAddress:02x} "
            f"{'IN' if ep.bEndpointAddress & 0x80 else 'OUT'} "
            f"{['ctrl', 'iso', 'bulk', 'intr'][ep.bmAttributes & 3]} "
            f"max{ep.wMaxPacketSize}" for ep in intf)
        drv = "?"
        try:
            drv = "kernel-driver" if d.is_kernel_driver_active(intf.bInterfaceNumber) else "free"
        except usb.core.USBError:
            pass
        mark = "  <- trackpad" if intf.bInterfaceNumber == tp.ifnum else ""
        print(f"  if{intf.bInterfaceNumber} alt{intf.bAlternateSetting} "
              f"class {intf.bInterfaceClass} proto {intf.bInterfaceProtocol} "
              f"[{drv}] eps: {eps}{mark}")
    print(f"Trackpad interface: {tp.ifnum}, interrupt OUT endpoint: "
          f"{hex(tp.out_ep) if tp.out_ep else 'none'}")

    tp.grab()
    try:
        try:
            desc = tp.report_descriptor()
            print(f"\nHID report descriptor ({len(desc)} bytes):\n  {hexs(desc)}")
            reports = parse_hid_descriptor(desc)
            print("Reports declared:")
            for (kind, rid), bits in sorted(reports.items(), key=lambda x: (x[0][1], x[0][0])):
                print(f"  {kind:7s} id 0x{rid:02x}  {bits // 8} bytes")
        except usb.core.USBError as e:
            reports = {}
            print(f"[!] could not read HID report descriptor: {e}")

        ids = sorted({rid for (kind, rid) in reports if kind == "Feature"} |
                     {MODE_REPORT, HOST_CLICK_REPORT})
        print("\nGET_REPORT(Feature):")
        for rid in ids:
            try:
                print(f"  0x{rid:02x}: {hexs(tp.get_report(TYPE_FEATURE, rid, 64))}")
            except usb.core.USBError as e:
                print(f"  0x{rid:02x}: error ({e})")
        out53 = ("Output", HAPTIC_REPORT) in reports
        f21 = ("Feature", HOST_CLICK_REPORT) in reports
        print("\nSummary:")
        print(f"  feature 0x21 (host-click) declared: {'YES' if f21 else 'no'}")
        print(f"  output 0x53 (actuator) declared:    {'YES' if out53 else 'no'}")
    finally:
        tp.release(restore=False)


def read_frames(tp, seconds):
    end = time.time() + seconds
    while time.time() < end:
        try:
            data = bytes(tp.dev.read(TP_EP, TP_DATALEN, timeout=200))
        except usb.core.USBTimeoutError:
            yield None
            continue
        except usb.core.USBError as e:
            if e.errno == 110:
                yield None
                continue
            raise
        yield data


def decode(data):
    if len(data) < TP_HEADER:
        return None
    button = data[TP_BUTTON]
    fingers = []
    raw_n = (len(data) - TP_HEADER) // TP_FSIZE
    for i in range(raw_n):
        off = TP_HEADER + TP_DELTA + i * TP_FSIZE
        if off + TP_FSIZE > len(data):
            break
        touch_major = struct.unpack_from("<h", data, off + F_TOUCH_MAJOR)[0]
        if touch_major == 0:
            continue
        fingers.append(struct.unpack_from("<h", data, off + F_PRESSURE)[0])
    return button, fingers


def cmd_watch(tp, args):
    tp.grab()
    try:
        tp.set_wellspring(True)
        if args.host_click:
            tp.set_host_click(True)
            print("[i] host-click ON: the firmware should no longer click by itself")
        print(f"[i] press, hold and push the trackpad for {args.seconds}s "
              "(Ctrl+C to stop)\n    button | max pressure | per-finger pressure")
        last = None
        peak = 0
        for data in read_frames(tp, args.seconds):
            if data is None:
                continue
            d = decode(data)
            if d is None:
                if args.raw:
                    print(f"  short packet: {hexs(data)}")
                continue
            button, fingers = d
            maxp = max(fingers, default=0)
            peak = max(peak, maxp)
            key = (button, maxp // max(args.step, 1), len(fingers))
            if key != last:
                print(f"    {button:6d} | {maxp:12d} | {fingers}")
                if args.raw:
                    print(f"      raw: {hexs(data[:TP_HEADER + TP_DELTA + TP_FSIZE])}")
                last = key
        print(f"[i] peak pressure seen: {peak}")
    except KeyboardInterrupt:
        pass
    finally:
        tp.release()


def build_pulse(template, strength, sharp, deep):
    p = list(template)
    if strength is not None:
        p[2] = strength & 0xFF
    if sharp is not None:
        p[5] = sharp & 0xFF
    if deep is not None:
        p[10] = deep & 0xFF
    return p


def cmd_buzz(tp, args):
    tp.grab()
    try:
        tp.set_wellspring(True)
        if not args.no_host_click:
            tp.set_host_click(True)
            print("[i] host-click ON")
        down = build_pulse(VIB_DOWN, args.strength, args.sharp, args.deep)
        up = build_pulse(VIB_UP, args.strength_up, args.sharp_up, args.deep_up)
        for i in range(args.count):
            try:
                via = tp.pulse(down, args.via)
                print(f"[{i + 1}/{args.count}] down pulse via {via}: {hexs(down)}")
                time.sleep(0.15)
                tp.pulse(up, args.via)
                print(f"         up pulse   via {via}: {hexs(up)}")
            except (usb.core.USBError, RuntimeError) as e:
                print(f"[!] pulse failed via {args.via}: {e}")
            time.sleep(1.0)
        print("[?] Did you feel/hear clicks without touching the trackpad?")
    except KeyboardInterrupt:
        pass
    finally:
        tp.release()


def cmd_restore(tp, args):
    try:
        if tp.dev.is_kernel_driver_active(tp.ifnum):
            tp.dev.detach_kernel_driver(tp.ifnum)
    except usb.core.USBError:
        pass
    try:
        usb.util.claim_interface(tp.dev, tp.ifnum)
    except usb.core.USBError:
        pass
    tp.release(restore="force")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pid", type=num, help="override USB product id")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("info")
    w = sub.add_parser("watch")
    w.add_argument("--host-click", action="store_true")
    w.add_argument("--seconds", type=float, default=20)
    w.add_argument("--step", type=int, default=10,
                   help="only print when max pressure moves by this much")
    w.add_argument("--raw", action="store_true")
    b = sub.add_parser("buzz")
    b.add_argument("--via", choices=("auto", "ep", "output", "feature"), default="auto")
    b.add_argument("--count", type=int, default=3)
    b.add_argument("--no-host-click", action="store_true")
    b.add_argument("--strength", type=num)
    b.add_argument("--sharp", type=num)
    b.add_argument("--deep", type=num)
    b.add_argument("--strength-up", type=num)
    b.add_argument("--sharp-up", type=num)
    b.add_argument("--deep-up", type=num)
    sub.add_parser("restore")
    args = ap.parse_args()

    tp = Trackpad(args.pid)
    {"info": cmd_info, "watch": cmd_watch, "buzz": cmd_buzz,
     "restore": cmd_restore}[args.cmd](tp, args)


if __name__ == "__main__":
    main()
