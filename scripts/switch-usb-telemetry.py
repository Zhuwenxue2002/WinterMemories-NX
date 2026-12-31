#!/usr/bin/env python3
"""Read-only ONX1 USB diagnostic telemetry client for WinterMemories (《冬日狂想曲》, zero external Python deps)."""

import argparse
import ctypes
import ctypes.util
import json
import struct
import sys
import time

VID = 0x057E
PID = 0x2000
VENDOR_CLASS = 0xFF
VENDOR_SUBCLASS = 0xFF
VENDOR_PROTOCOL = 0x00
BULK_ATTR_MASK = 0x03
BULK_ATTR_VAL = 0x02
EP_DIR_IN = 0x80
REPLY_HDR = struct.Struct("<4sII")
MAX_PAYLOAD_BYTES = 128 * 1024
CHUNK_BYTES = 4096

LIBUSB_ERROR_IO = -1
LIBUSB_ERROR_ACCESS = -3
LIBUSB_ERROR_NO_DEVICE = -4
LIBUSB_ERROR_BUSY = -6
LIBUSB_ERROR_TIMEOUT = -7
LIBUSB_ERROR_OVERFLOW = -8
LIBUSB_ERROR_PIPE = -9

_RECOVERABLE_LIBUSB_RCS = frozenset({
    LIBUSB_ERROR_IO,
    LIBUSB_ERROR_NO_DEVICE,
    LIBUSB_ERROR_BUSY,
    LIBUSB_ERROR_TIMEOUT,
    LIBUSB_ERROR_OVERFLOW,
    LIBUSB_ERROR_PIPE,
})


class UsbError(RuntimeError):
    def __init__(self, message: str, rc: int | None = None, recoverable: bool = False) -> None:
        super().__init__(message)
        self.rc = rc
        self.recoverable = recoverable


class _DeviceDesc(ctypes.Structure):
    _fields_ = [
        ("bLength", ctypes.c_uint8), ("bDescriptorType", ctypes.c_uint8),
        ("bcdUSB", ctypes.c_uint16), ("bDeviceClass", ctypes.c_uint8),
        ("bDeviceSubClass", ctypes.c_uint8), ("bDeviceProtocol", ctypes.c_uint8),
        ("bMaxPacketSize0", ctypes.c_uint8), ("idVendor", ctypes.c_uint16),
        ("idProduct", ctypes.c_uint16), ("bcdDevice", ctypes.c_uint16),
        ("iManufacturer", ctypes.c_uint8), ("iProduct", ctypes.c_uint8),
        ("iSerialNumber", ctypes.c_uint8), ("bNumConfigurations", ctypes.c_uint8),
    ]


class _EndpointDesc(ctypes.Structure):
    _fields_ = [
        ("bLength", ctypes.c_uint8), ("bDescriptorType", ctypes.c_uint8),
        ("bEndpointAddress", ctypes.c_uint8), ("bmAttributes", ctypes.c_uint8),
        ("wMaxPacketSize", ctypes.c_uint16), ("bInterval", ctypes.c_uint8),
        ("bRefresh", ctypes.c_uint8), ("bSynchAddress", ctypes.c_uint8),
        ("extra", ctypes.c_void_p), ("extra_length", ctypes.c_int),
    ]


class _InterfaceDesc(ctypes.Structure):
    _fields_ = [
        ("bLength", ctypes.c_uint8), ("bDescriptorType", ctypes.c_uint8),
        ("bInterfaceNumber", ctypes.c_uint8), ("bAlternateSetting", ctypes.c_uint8),
        ("bNumEndpoints", ctypes.c_uint8), ("bInterfaceClass", ctypes.c_uint8),
        ("bInterfaceSubClass", ctypes.c_uint8), ("bInterfaceProtocol", ctypes.c_uint8),
        ("iInterface", ctypes.c_uint8), ("endpoint", ctypes.POINTER(_EndpointDesc)),
        ("extra", ctypes.c_void_p), ("extra_length", ctypes.c_int),
    ]


class _Interface(ctypes.Structure):
    _fields_ = [("altsetting", ctypes.POINTER(_InterfaceDesc)), ("num_altsetting", ctypes.c_int)]


class _ConfigDesc(ctypes.Structure):
    _fields_ = [
        ("bLength", ctypes.c_uint8), ("bDescriptorType", ctypes.c_uint8),
        ("wTotalLength", ctypes.c_uint16), ("bNumInterfaces", ctypes.c_uint8),
        ("bConfigurationValue", ctypes.c_uint8), ("iConfiguration", ctypes.c_uint8),
        ("bmAttributes", ctypes.c_uint8), ("MaxPower", ctypes.c_uint8),
        ("interface", ctypes.POINTER(_Interface)), ("extra", ctypes.c_void_p),
        ("extra_length", ctypes.c_int),
    ]


def _load_libusb() -> ctypes.CDLL:
    for name in ("libusb-1.0.so.0", ctypes.util.find_library("usb-1.0") or ""):
        if not name:
            continue
        try:
            lib = ctypes.CDLL(name)
            break
        except OSError:
            continue
    else:
        raise RuntimeError("未找到 libusb-1.0.so.0，请确认宿主机已安装 libusb。")
    vp = ctypes.c_void_p
    lib.libusb_init.argtypes = [ctypes.POINTER(vp)]
    lib.libusb_exit.argtypes = [vp]
    lib.libusb_get_device_list.argtypes = [vp, ctypes.POINTER(ctypes.POINTER(vp))]
    lib.libusb_get_device_list.restype = ctypes.c_ssize_t
    lib.libusb_free_device_list.argtypes = [ctypes.POINTER(vp), ctypes.c_int]
    lib.libusb_get_device_descriptor.argtypes = [vp, ctypes.POINTER(_DeviceDesc)]
    lib.libusb_open.argtypes = [vp, ctypes.POINTER(vp)]
    lib.libusb_close.argtypes = [vp]
    lib.libusb_get_active_config_descriptor.argtypes = [vp, ctypes.POINTER(ctypes.POINTER(_ConfigDesc))]
    lib.libusb_get_config_descriptor.argtypes = [vp, ctypes.c_uint8, ctypes.POINTER(ctypes.POINTER(_ConfigDesc))]
    lib.libusb_free_config_descriptor.argtypes = [ctypes.POINTER(_ConfigDesc)]
    lib.libusb_claim_interface.argtypes = [vp, ctypes.c_int]
    lib.libusb_release_interface.argtypes = [vp, ctypes.c_int]
    lib.libusb_set_interface_alt_setting.argtypes = [vp, ctypes.c_int, ctypes.c_int]
    lib.libusb_clear_halt.argtypes = [vp, ctypes.c_uint8]
    lib.libusb_bulk_transfer.argtypes = [
        vp, ctypes.c_uint8, ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.c_uint
    ]
    lib.libusb_error_name.argtypes = [ctypes.c_int]
    lib.libusb_error_name.restype = ctypes.c_char_p
    return lib


class OnxUsbClient:
    def __init__(self, timeout_ms: int) -> None:
        self.lib = _load_libusb()
        self.timeout_ms = max(100, timeout_ms)
        self.ctx = ctypes.c_void_p()
        self.handle = ctypes.c_void_p()
        self.iface_num = -1
        self.alt_setting = 0
        self.claimed = False
        self.ep_in = 0
        self.ep_out = 0
        self.ep_in_mps = 512

    def _err(self, rc: int) -> str:
        name = self.lib.libusb_error_name(rc)
        return f"{name.decode('ascii', 'replace')} ({rc})" if name else str(rc)

    def __enter__(self) -> "OnxUsbClient":
        rc = self.lib.libusb_init(ctypes.byref(self.ctx))
        if rc != 0:
            raise RuntimeError(f"libusb_init 失败: {self._err(rc)}")
        try:
            devs = ctypes.POINTER(ctypes.c_void_p)()
            cnt = self.lib.libusb_get_device_list(self.ctx, ctypes.byref(devs))
            if cnt < 0:
                raise UsbError(
                    f"枚举 USB 设备失败: {self._err(int(cnt))}",
                    rc=int(cnt),
                    recoverable=int(cnt) in _RECOVERABLE_LIBUSB_RCS,
                )
            try:
                open_err = 0
                found_dev = None
                for i in range(int(cnt)):
                    dev = devs[i]
                    dd = _DeviceDesc()
                    if self.lib.libusb_get_device_descriptor(dev, ctypes.byref(dd)) != 0:
                        continue
                    if dd.idVendor != VID or dd.idProduct != PID:
                        continue
                    rc = self.lib.libusb_open(dev, ctypes.byref(self.handle))
                    if rc == 0:
                        found_dev = dev
                        break
                    open_err = rc
                if not found_dev:
                    if open_err == LIBUSB_ERROR_ACCESS:
                        raise UsbError(
                            "检测到 Switch (057e:2000) 但无访问权限，请检查 udev 规则或权限。",
                            rc=open_err,
                            recoverable=False,
                        )
                    if open_err == LIBUSB_ERROR_BUSY:
                        raise UsbError(
                            "Switch USB 接口正被其他程序占用（例如 DBI），请先关闭占用程序。",
                            rc=open_err,
                            recoverable=True,
                        )
                    raise UsbError(
                        "未找到 Switch USB 只读诊断设备 (057e:2000)。请确认 USB 已连接、"
                        "WinterMemories（冬日狂想曲）已启动且已在设置中开启「USB 只读诊断遥测」。",
                        rc=open_err if open_err != 0 else LIBUSB_ERROR_NO_DEVICE,
                        recoverable=True,
                    )
                self._discover_vendor_interface(found_dev)
            finally:
                self.lib.libusb_free_device_list(devs, 1)
            rc = self.lib.libusb_claim_interface(self.handle, self.iface_num)
            if rc != 0:
                raise UsbError(
                    f"认领 USB 接口 #{self.iface_num} 失败: {self._err(rc)}",
                    rc=rc,
                    recoverable=rc in _RECOVERABLE_LIBUSB_RCS,
                )
            self.claimed = True
            if self.alt_setting != 0:
                rc = self.lib.libusb_set_interface_alt_setting(
                    self.handle, self.iface_num, self.alt_setting
                )
                if rc != 0:
                    raise UsbError(
                        f"设置 USB 接口 #{self.iface_num} alt={self.alt_setting} 失败: {self._err(rc)}",
                        rc=rc,
                        recoverable=rc in _RECOVERABLE_LIBUSB_RCS,
                    )
            self._drain_stale_in()
            return self
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def _discover_vendor_interface(self, dev: ctypes.c_void_p) -> None:
        cfg = ctypes.POINTER(_ConfigDesc)()
        rc = self.lib.libusb_get_active_config_descriptor(dev, ctypes.byref(cfg))
        if rc != 0:
            rc = self.lib.libusb_get_config_descriptor(dev, 0, ctypes.byref(cfg))
            if rc != 0:
                raise UsbError(
                    f"读取 USB 配置描述符失败: {self._err(rc)}",
                    rc=rc,
                    recoverable=rc in _RECOVERABLE_LIBUSB_RCS,
                )
        preferred: tuple[int, int, int, int, int] | None = None
        fallback: tuple[int, int, int, int, int] | None = None
        try:
            for idx in range(cfg.contents.bNumInterfaces):
                iface = cfg.contents.interface[idx]
                for alt_idx in range(iface.num_altsetting):
                    desc = iface.altsetting[alt_idx]
                    if desc.bInterfaceClass != VENDOR_CLASS:
                        continue
                    ep_in = ep_out = 0
                    ep_in_mps = 512
                    for ep_idx in range(desc.bNumEndpoints):
                        ep = desc.endpoint[ep_idx]
                        if (ep.bmAttributes & BULK_ATTR_MASK) != BULK_ATTR_VAL:
                            continue
                        if ep.bEndpointAddress & EP_DIR_IN:
                            if not ep_in:
                                ep_in = ep.bEndpointAddress
                                raw_mps = int(ep.wMaxPacketSize) & 0x07FF
                                ep_in_mps = (
                                    raw_mps
                                    if (0 < raw_mps <= CHUNK_BYTES and (CHUNK_BYTES % raw_mps) == 0)
                                    else 512
                                )
                        else:
                            if not ep_out:
                                ep_out = ep.bEndpointAddress
                    if ep_in and ep_out:
                        cand = (
                            desc.bInterfaceNumber,
                            desc.bAlternateSetting,
                            ep_in,
                            ep_out,
                            ep_in_mps,
                        )
                        if (
                            desc.bInterfaceSubClass == VENDOR_SUBCLASS
                            and desc.bInterfaceProtocol == VENDOR_PROTOCOL
                        ):
                            preferred = cand
                            break
                        if fallback is None:
                            fallback = cand
                if preferred is not None:
                    break
        finally:
            self.lib.libusb_free_config_descriptor(cfg)
        chosen = preferred or fallback
        if chosen is None:
            raise UsbError(
                "设备 057e:2000 缺少 vendor bulk (0xFF) 接口，请确认当前运行的是 WinterMemories（冬日狂想曲）。",
                recoverable=True,
            )
        self.iface_num, self.alt_setting, self.ep_in, self.ep_out, self.ep_in_mps = chosen

    def _clear_halt_quiet(self, ep: int) -> None:
        if self.handle and ep:
            try:
                self.lib.libusb_clear_halt(self.handle, ep)
            except Exception:
                pass

    def _drain_stale_in(self) -> None:
        buf = (ctypes.c_uint8 * CHUNK_BYTES)()
        got = ctypes.c_int(0)
        for _ in range(34):
            rc = self.lib.libusb_bulk_transfer(
                self.handle, self.ep_in, buf, CHUNK_BYTES, ctypes.byref(got), 20
            )
            if rc == LIBUSB_ERROR_PIPE:
                self._clear_halt_quiet(self.ep_in)
                break
            if rc == LIBUSB_ERROR_TIMEOUT or rc != 0 or got.value == 0:
                break

    def _resync_after_error(self, ep: int, rc: int | None = None) -> None:
        if rc in (LIBUSB_ERROR_PIPE, LIBUSB_ERROR_OVERFLOW, None):
            self._clear_halt_quiet(ep)
            if ep != self.ep_in and rc == LIBUSB_ERROR_PIPE:
                self._clear_halt_quiet(self.ep_in)
        if rc not in (LIBUSB_ERROR_NO_DEVICE, LIBUSB_ERROR_IO):
            self._drain_stale_in()

    def _remaining_ms(self, ep: int, deadline: float) -> int:
        rem_ms = int((deadline - time.monotonic()) * 1000.0)
        if rem_ms <= 0:
            self._resync_after_error(ep, LIBUSB_ERROR_TIMEOUT)
            raise UsbError(
                f"USB 传输超时 (ep=0x{ep:02x}): {self._err(LIBUSB_ERROR_TIMEOUT)}",
                rc=LIBUSB_ERROR_TIMEOUT,
                recoverable=True,
            )
        return rem_ms

    def _bulk_in_once(self, deadline: float, req_len: int = CHUNK_BYTES) -> bytes:
        rem_ms = self._remaining_ms(self.ep_in, deadline)
        xfer_len = max(1, min(CHUNK_BYTES, req_len))
        buf = (ctypes.c_uint8 * xfer_len)()
        transferred = ctypes.c_int(0)
        rc = self.lib.libusb_bulk_transfer(
            self.handle, self.ep_in, buf, xfer_len, ctypes.byref(transferred), rem_ms
        )
        if rc != 0:
            self._resync_after_error(self.ep_in, rc)
            raise UsbError(
                f"USB 传输失败 (ep=0x{self.ep_in:02x}): {self._err(rc)}",
                rc=rc,
                recoverable=rc in _RECOVERABLE_LIBUSB_RCS,
            )
        if transferred.value <= 0:
            self._resync_after_error(self.ep_in, None)
            raise UsbError(
                f"USB 提前返回 0 字节 (ep=0x{self.ep_in:02x})，请检查连接状态。",
                recoverable=True,
            )
        return bytes(buf[: transferred.value])

    def _bulk_exact(
        self,
        ep: int,
        length: int,
        data: bytes | None = None,
        deadline: float | None = None,
    ) -> bytes:
        if deadline is None:
            deadline = time.monotonic() + (self.timeout_ms / 1000.0)
        if length <= 0:
            return b""
        if data is None:
            mps = (
                self.ep_in_mps
                if (0 < self.ep_in_mps <= CHUNK_BYTES and (CHUNK_BYTES % self.ep_in_mps) == 0)
                else 512
            )
            out = bytearray()
            while len(out) < length:
                need = length - len(out)
                req_len = min(CHUNK_BYTES, ((need + mps - 1) // mps) * mps)
                chunk = self._bulk_in_once(deadline, req_len)
                if len(chunk) > need:
                    self._resync_after_error(ep, None)
                    raise UsbError(
                        f"USB 接收长度失步 (ep=0x{ep:02x}): 收到 {len(out) + len(chunk)} B > 期望 {length} B",
                        recoverable=True,
                    )
                out.extend(chunk)
            return bytes(out)

        buf = (ctypes.c_uint8 * length)()
        ctypes.memmove(buf, data, length)
        done = 0
        while done < length:
            rem_ms = self._remaining_ms(ep, deadline)
            step = min(CHUNK_BYTES, length - done)
            transferred = ctypes.c_int(0)
            rc = self.lib.libusb_bulk_transfer(
                self.handle, ep, ctypes.byref(buf, done), step, ctypes.byref(transferred), rem_ms
            )
            if rc != 0:
                self._resync_after_error(ep, rc)
                raise UsbError(
                    f"USB 传输失败 (ep=0x{ep:02x}): {self._err(rc)}",
                    rc=rc,
                    recoverable=rc in _RECOVERABLE_LIBUSB_RCS,
                )
            if transferred.value <= 0:
                self._resync_after_error(ep, None)
                raise UsbError(
                    f"USB 提前返回 0 字节 (ep=0x{ep:02x})，请检查连接状态。",
                    recoverable=True,
                )
            done += transferred.value
        return bytes(buf)

    def request(self, opcode: str) -> str:
        deadline = time.monotonic() + (self.timeout_ms / 1000.0)
        req = b"ONX" + opcode.encode("ascii")
        self._bulk_exact(self.ep_out, len(req), req, deadline=deadline)
        first = self._bulk_in_once(deadline)
        if len(first) < REPLY_HDR.size:
            self._resync_after_error(self.ep_in, None)
            raise UsbError(
                f"ONX1 应答头过短: 收到 {len(first)} B < {REPLY_HDR.size} B",
                recoverable=True,
            )
        magic, cmd_echo, payload_len = REPLY_HDR.unpack_from(first, 0)
        if magic != b"ONXR":
            self._resync_after_error(self.ep_in, None)
            raise UsbError(f"无效 ONX1 应答头魔数: {magic!r}", recoverable=True)
        if cmd_echo != ord(opcode):
            self._resync_after_error(self.ep_in, None)
            raise UsbError(
                f"应答指令不匹配: 期望 0x{ord(opcode):02x}, 实际 0x{cmd_echo:02x}",
                recoverable=True,
            )
        if payload_len > MAX_PAYLOAD_BYTES:
            self._resync_after_error(self.ep_in, None)
            raise UsbError(
                f"应答载荷超限: {payload_len} > {MAX_PAYLOAD_BYTES}",
                recoverable=True,
            )
        extra = first[REPLY_HDR.size :]
        if len(extra) > payload_len:
            self._resync_after_error(self.ep_in, None)
            raise UsbError(
                f"ONX1 应答长度失步: 首包携带 {len(extra)} B > 声明载荷 {payload_len} B",
                recoverable=True,
            )
        remaining = payload_len - len(extra)
        tail = self._bulk_exact(self.ep_in, remaining, deadline=deadline) if remaining > 0 else b""
        return (extra + tail).decode("utf-8", errors="replace")

    def __exit__(self, *_exc: object) -> None:
        if self.handle:
            if self.claimed and self.iface_num >= 0:
                self.lib.libusb_release_interface(self.handle, self.iface_num)
                self.claimed = False
            self.lib.libusb_close(self.handle)
            self.handle = ctypes.c_void_p()
        if self.ctx:
            self.lib.libusb_exit(self.ctx)
            self.ctx = ctypes.c_void_p()


def _write_raw(text: str) -> None:
    if text:
        sys.stdout.write(text)
        if not text.endswith("\n"):
            sys.stdout.write("\n")
    sys.stdout.flush()


def _print_json_reply(text: str, raw: bool) -> int:
    if raw:
        _write_raw(text)
        return 0
    stripped = text.strip()
    if stripped.startswith("ERR"):
        print(f"设备返回错误: {stripped}", file=sys.stderr, flush=True)
        return 1
    try:
        obj = json.loads(text)
    except json.JSONDecodeError as exc:
        print(
            f"解析设备 JSON 应答失败: {exc} (原始响应: {stripped[:120]!r})",
            file=sys.stderr,
            flush=True,
        )
        return 1
    print(json.dumps(obj, ensure_ascii=False, indent=2), flush=True)
    return 0


def _print_logs(text: str, raw: bool) -> None:
    if raw:
        _write_raw(text)
        return
    for line in text.splitlines():
        if not line.strip():
            continue
        try:
            obj = json.loads(line)
            print(
                f"#{obj.get('seq', 0):04d} [{obj.get('ts_ms', 0):>8d}ms] "
                f"[{obj.get('lvl', 'LOG')}][{obj.get('tag', '')}] {obj.get('msg', '')}"
            )
        except json.JSONDecodeError:
            print(line)
    sys.stdout.flush()


def _run_follow(timeout_ms: int, interval_s: float, raw: bool) -> int:
    follow_timeout_ms = min(timeout_ms, 1000)
    poll_interval = max(0.05, interval_s)
    backoff_s = 0.5
    max_backoff_s = 3.0
    disconnected_notice_printed = False
    had_connection = False

    while True:
        try:
            with OnxUsbClient(follow_timeout_ms) as client:
                if disconnected_notice_printed:
                    print(
                        "[WinterMemories] 已重新连接 Switch USB 遥测，继续拉取日志。",
                        file=sys.stderr,
                        flush=True,
                    )
                disconnected_notice_printed = False
                had_connection = True
                backoff_s = 0.5
                while True:
                    chunk = client.request("D")
                    if chunk:
                        _print_logs(chunk, raw)
                    time.sleep(poll_interval)
        except UsbError as exc:
            if not exc.recoverable:
                raise
            if not disconnected_notice_printed:
                prefix = "USB 连接中断" if had_connection else "等待 Switch USB 遥测上线"
                print(
                    f"[WinterMemories] {prefix}（{exc}），自动重连中（Ctrl-C 退出）...",
                    file=sys.stderr,
                    flush=True,
                )
                disconnected_notice_printed = True
            time.sleep(backoff_s)
            backoff_s = min(max_backoff_s, backoff_s * 1.5)


def main() -> int:
    shared = argparse.ArgumentParser(add_help=False)
    shared.add_argument(
        "--timeout",
        type=float,
        default=argparse.SUPPRESS,
        help="USB transfer timeout in seconds (default: 3.0; capped at 1.0s in follow mode)",
    )
    shared.add_argument(
        "--raw",
        action="store_true",
        default=argparse.SUPPRESS,
        help="Print raw UTF-8/JSON payload without formatting",
    )

    parser = argparse.ArgumentParser(
        description="Read-only ONX1 USB diagnostic telemetry client for WinterMemories (057e:2000).",
        parents=[shared],
    )
    sub = parser.add_subparsers(dest="cmd", required=True)
    for name, help_txt in (
        ("ping", "Check USB connectivity and ONX1 protocol version"),
        ("snapshot", "Fetch live runtime health snapshot JSON"),
        ("errors", "Fetch dedicated 64-slot structured failure event ring"),
        ("logs", "Fetch all buffered sanitized logs (JSONL)"),
    ):
        sub.add_parser(name, parents=[shared], help=help_txt)
    p_follow = sub.add_parser(
        "follow", parents=[shared], help="Incrementally poll new logs ('D') until Ctrl-C"
    )
    p_follow.add_argument(
        "--interval", type=float, default=1.0, help="Polling interval in seconds (default: 1.0)"
    )

    args = parser.parse_args()
    raw = getattr(args, "raw", False)
    timeout_s = getattr(args, "timeout", 3.0)
    timeout_ms = int(max(0.1, timeout_s) * 1000.0)
    try:
        if args.cmd == "follow":
            return _run_follow(timeout_ms, args.interval, raw)
        with OnxUsbClient(timeout_ms) as client:
            if args.cmd == "ping":
                _write_raw(client.request("P"))
                return 0
            if args.cmd == "snapshot":
                return _print_json_reply(client.request("S"), raw)
            if args.cmd == "errors":
                return _print_json_reply(client.request("E"), raw)
            if args.cmd == "logs":
                _print_logs(client.request("L"), raw)
                return 0
        return 0
    except KeyboardInterrupt:
        return 0
    except Exception as exc:
        print(f"错误: {exc}", file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
