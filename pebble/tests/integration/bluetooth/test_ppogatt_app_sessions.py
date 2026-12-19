# SPDX-FileCopyrightText: 2026 Core Devices LLC
# SPDX-License-Identifier: Apache-2.0

"""A phone app's own PPoGATT services, each naming a watch app by UUID: the
phone hosts the system service and one more per app it exchanges AppMessage
with.

On a build that refuses app services, run with ``PPOG_APP_SESSIONS=baseline``:
the baseline tests pass and the restored-behaviour tests are expected failures.

``PPOG_APP_PBW`` is the path to the app, a JS-free .pbw that uses AppMessage,
installed over the system session. Without it, the scenarios that need an app
are skipped."""

import json
import os
import re
import struct
import threading
import time
import uuid
import zipfile

import pytest
from harness.ble import FORWARD, PPOG_FORWARD_META, REVERSED
from harness.ble.ppogatt import PPoGATT
from harness.errors import WatchTimeout
from pebble_harness.phone import IOS, Inbox

pytestmark = pytest.mark.integration_boards("qemu_pebble/m33")

# --- What the firmware under test is expected to do ---------------------------
# Everything that differs between the build that refuses app services
# (baseline) and the one that serves them (restored) is here.

#: ``baseline`` or ``restored``.
MODE = os.environ.get("PPOG_APP_SESSIONS", "restored")
RESTORED = MODE == "restored"
#: Logged for a service whose meta names an app.
APP_REFUSED_LOG = r"Not the system service"
#: Logged for each session that opens, the system one included.
SESSION_OPENED_LOG = (
    r"PPoGATT Session is opened \((\w+), Vers: (\d+) TXW: (\d+) RXW: (\d+)\)"
)
#: Logged when the system session closes. The console's hybrid session also
#: closes as PPoGATT takes priority; it must not count. The watch truncates log
#: lines, so an app session's line is cut off inside the transport name.
SESSION_CLOSED_LOG = r"Session event: is_open=0, destination=S"
#: Logged when an app's session closes.
APP_SESSION_CLOSED_LOG = r"Session event: is_open=0, destination=A"
#: Logged when the same app's service is found twice and one is dropped.
DUPLICATE_LOG = r"Found another PPoGATT server\. Keeping only the last one\."
#: The meta of an app service: PPoGATT version range, app UUID, session type.
APP_META_VERSIONS = (1, 1)
APP_META_SESSION_TYPE = 0
#: Logged each time an app opens its AppMessage inbox; Luped does it once after a fresh start.
INBOX_OPEN_LOG = r"app_message_open\(\) called with app_message_inbox_size_maximum"
INBOX_OPENS = 1
LISTEN_SETTLE_S = 15.0
# --- End of expectations ------------------------------------------------------

restored_behaviour = pytest.mark.xfail(
    not RESTORED,
    reason="needs firmware that serves PPoGATT sessions for apps",
    raises=(AssertionError, WatchTimeout),
    strict=True,
)

#: The app: a .pbw of the platform under test, installed through the phone.
APP_PBW = os.environ.get("PPOG_APP_PBW")
# A system service whose session also carries the apps' messages (session
# type 1, no app): the Pebble app relays those of JS-free apps on it.
HYBRID_META = bytes([1, 1]) + bytes(16) + bytes([1])
OTHER_UUID = uuid.UUID("738255f4-b58b-41cd-a7ae-27fc80e81fcb")
STRANGER_UUID = uuid.UUID("3b0b7c4f-0e1a-4d3a-9c47-6a0c3d1e2f50")

META_ENDPOINT = 0x0000
#: The meta error for an endpoint app sessions may not use.
DISALLOWED = 0xDD
APP_MESSAGE_ENDPOINT = 0x0030
REMOTE_VERSION_ENDPOINT = 0x0011
APP_RUN_STATE_ENDPOINT = 0x0034
PING_ENDPOINT = 0x07D1
BLOB_DB_ENDPOINT = 0xB1DB
PUSH = 0x01
ACK = 0xFF
NACK = 0x7F
TUPLE_CSTRING = 1
DATA_KEY = 10001
# The phone's version reply, announcing 8 KiB AppMessages.
REMOTE_VERSION_REPLY = (
    bytes([0x01])
    + b"\xff" * 4
    + bytes(4)
    + bytes([0, 0, 0, 1])
    + bytes([2, 4, 4, 2])
    + bytes([0x20])
    + bytes(7)
)

OPEN_S = 15.0
QUIET_S = 6.0
INSTALL_S = 120.0
# The firmware gives an app service five uncompleted resets (each after two
# acks time out, ~6 s apart) before stalling it.
STALL_S = 90.0
#: A stalled app client starts over by itself after 30, 60, then every 120 s,
#: and at once when the phone's services change.
REOPEN_S = 180.0


# --- The phone's app services -------------------------------------------------


class AppService:
    """A PPoGATT service the phone hosts for one app, with its own session
    and its own stream of Pebble Protocol frames."""

    #: The PPoGATT implementation behind the service; the harness's own when
    #: ``None``.
    transport = None

    def __init__(self, link, app_uuid, versions=APP_META_VERSIONS):
        self.link = link
        self.app_uuid = app_uuid
        self.meta = bytes(versions) + app_uuid.bytes + bytes([APP_META_SESSION_TYPE])
        self.inbox = Inbox()
        self.service = None
        self._ppog = None
        self._buffer = b""
        self._lock = threading.Lock()

    @property
    def is_open(self):
        return self._ppog is not None and self._ppog.is_open

    def publish(self):
        """Add the service to the phone's GATT server; on the link's loop."""
        import asyncio

        from bumble.gatt import Characteristic, CharacteristicValue, Service
        from harness.ble import (
            PPOG_FORWARD_DATA_CHARACTERISTIC,
            PPOG_FORWARD_META_CHARACTERISTIC,
            PPOG_FORWARD_SERVICE,
        )
        from harness.ble.ppogatt import PPoGATT

        def on_write(connection, value):
            self._ppog.mtu = self.link.att_mtu
            self._ppog.receive(bytes(value))

        self.data = Characteristic(
            PPOG_FORWARD_DATA_CHARACTERISTIC,
            Characteristic.NOTIFY | Characteristic.WRITE_WITHOUT_RESPONSE,
            Characteristic.WRITEABLE,
            CharacteristicValue(write=on_write),
        )
        meta = Characteristic(
            PPOG_FORWARD_META_CHARACTERISTIC,
            Characteristic.READ,
            Characteristic.READABLE,
            self.meta,
        )
        self.service = Service(PPOG_FORWARD_SERVICE, [self.data, meta])
        self._ppog = (self.transport or PPoGATT)(
            write=self._write,
            on_data=self._on_data,
            on_reset=self._on_reset,
        )
        self.link._device.add_service(self.service)

        async def tick():
            while True:
                await asyncio.sleep(0.5)
                self._ppog.tick()

        self._ticker = asyncio.ensure_future(tick())

    def _write(self, packet):
        import asyncio

        asyncio.ensure_future(
            self.link._device.notify_subscriber(
                self.link._connection, self.data, packet
            )
        )

    def _on_reset(self):
        self._buffer = b""

    def _on_data(self, data):
        self._buffer += data
        while len(self._buffer) >= 4:
            (length,) = struct.unpack(">H", self._buffer[:2])
            if len(self._buffer) < length + 4:
                break
            frame, self._buffer = self._buffer[: length + 4], self._buffer[length + 4 :]
            self.inbox(frame)
            self._answer(frame)

    def _answer(self, frame):
        """What a phone app answers by itself: the watch's version request,
        and the Ack of an AppMessage."""
        endpoint = struct.unpack_from(">H", frame, 2)[0]
        payload = frame[4:]
        if endpoint == REMOTE_VERSION_ENDPOINT and payload[:1] == b"\x00":
            self._send_now(REMOTE_VERSION_ENDPOINT, REMOTE_VERSION_REPLY)
        elif endpoint == APP_MESSAGE_ENDPOINT and payload[:1] == bytes([PUSH]):
            self._send_now(APP_MESSAGE_ENDPOINT, bytes([ACK, payload[1]]))

    def _send_now(self, endpoint, payload):
        self._ppog.send(struct.pack(">HH", len(payload), endpoint) + payload)

    def send(self, endpoint, payload):
        """Send a Pebble Protocol frame on this session."""
        self.link._loop.call_soon_threadsafe(self._send_now, endpoint, payload)

    def wait_open(self, timeout=OPEN_S):
        deadline = time.monotonic() + timeout
        while not self.is_open:
            if time.monotonic() > deadline:
                return False
            time.sleep(0.1)
        return True

    def push(self, transaction, app_uuid, tuples, timeout=10.0):
        """Push an AppMessage dictionary on the session: the watch's ACK or
        NACK, or None when it answers neither."""
        # Clear of the transaction IDs the app itself uses.
        transaction += 0x40
        since = self.inbox.mark()
        self.send(APP_MESSAGE_ENDPOINT, _push(transaction, app_uuid, tuples))
        try:
            reply = self.inbox.wait(
                APP_MESSAGE_ENDPOINT,
                lambda p: p[0] in (ACK, NACK) and p[1] == transaction,
                timeout,
                since,
            )
        except WatchTimeout:
            return None
        return reply[0]


def _push(transaction, app_uuid, tuples):
    body = b"".join(
        struct.pack("<IBH", key, TUPLE_CSTRING, len(value) + 1) + value.encode() + b"\0"
        for key, value in tuples
    )
    return (
        struct.pack("<BB", PUSH, transaction)
        + app_uuid.bytes
        + struct.pack("<B", len(tuples))
        + body
    )


# --- The plugin's PPoGATT bytes -----------------------------------------------
# Translated by hand from the Swift package's PebbleTransport.swift, not built
# from the harness's helper, so that a difference between the two shows up here.

#: The Luped CGM watch app, whose UUID the plugin's service carries.
LUPED_UUID = uuid.UUID("bf32924c-4839-449e-9e56-ee190249acb2")
#: Service meta: min 1, max 1, app UUID, session type 0
#: (PebbleTransport.metaValue, PebbleTransport.swift:365-370).
PLUGIN_META = bytes.fromhex("0101bf32924c4839449e9e56ee190249acb200")
#: Reset complete: header type 3 with sequence 0, then the windows [4, 4]
#: (windowPayload, :373; sendPacket(type: typeResetComplete, ...), :539, :546,
#: :646-648).
PLUGIN_RESET_COMPLETE = bytes.fromhex("030404")
#: The plugin's own reset request: type 2, sequence 0, payload [version 1]
#: (requestSessionReset, :674; it sends no serial, unlike the watch).
PLUGIN_RESET_REQUEST = bytes.fromhex("0201")
#: The reply to the watch's version request (PhoneVersion.response,
#: :57-65): response command, deprecated protocol version, deprecated session
#: capabilities, platform flags (iOS), response version 2 with app 4.4.2,
#: 8 KiB AppMessage capability.
PLUGIN_PHONE_VERSION_RESPONSE = bytes.fromhex(
    "01ffffffff0000000000000001020404022000000000000000"
)
#: ... as one Pebble Protocol frame: big-endian length 25, endpoint 0x0011
#: (PebbleTransport.frame, :604-609; handled at :786-789).
PLUGIN_PHONE_VERSION_FRAME = bytes.fromhex("00190011") + PLUGIN_PHONE_VERSION_RESPONSE
#: An AppMessage push for Luped (pushMessage, :346-358; framed as above):
#: push, transaction 0x41, app UUID, 1 tuple, key 10001 (u32 LE), type 1
#: (C string), length 3 (u16 LE), "[]\0".
PLUGIN_PUSH_FRAME = bytes.fromhex(
    "001d00300141bf32924c4839449e9e56ee190249acb201112700000103005b5d00"
)
PLUGIN_PUSH_TRANSACTION = 0x41
#: The window the plugin offers and uses (PPoGATT.windowSize, :24).
PLUGIN_WINDOW = 4
PLUGIN_PACKET_ACK = 1  # header type bits of an ACK, sequence in the upper five
PLUGIN_PACKET_DATA = 0


class PluginPPoGATT:
    """The plugin's PPoGATT session, transcribed from handlePacket
    (:530-570), sendFrame and pumpOutbound (:589-622), and processInboundFrames
    (:768-813): it answers every watch packet as the plugin does."""

    def __init__(self, write, on_data, on_reset=None):
        self._write_packet = write
        self._frame_seen = on_data
        self.mtu = 23
        self.sent = []  # every packet written, as the watch receives it
        self._reset()

    def _reset(self):
        self.is_open = False
        self._resetting = None  # None, or whether we started the reset
        self._next_in = 0
        self._last_ack = None
        self._next_out = 0
        self._window = PLUGIN_WINDOW
        self._inflight = []  # sequence numbers
        self._chunks = []
        self._frames = b""

    def _write(self, packet):
        self.sent.append(packet)
        self._write_packet(packet)

    def request_reset(self):
        """requestSessionReset (:671-675)."""
        self._reset()
        self._resetting = True
        self._write(PLUGIN_RESET_REQUEST)

    def receive(self, packet):
        kind, sequence = packet[0] & 0b111, packet[0] >> 3
        if kind == 2:  # reset request
            self._reset()
            self._resetting = False
            self._write(PLUGIN_RESET_COMPLETE)
        elif kind == 3:  # reset complete
            if self._resetting is None:
                return
            if self._resetting:
                self._write(PLUGIN_RESET_COMPLETE)
            # window(resetComplete:), :378-381
            self._window = (
                min(PLUGIN_WINDOW, max(packet[1], 1)) if len(packet) >= 3 else 4
            )
            self._resetting = None
            self.is_open = True
        elif kind == PLUGIN_PACKET_ACK and self.is_open:
            if sequence in self._inflight:
                del self._inflight[: self._inflight.index(sequence) + 1]
                self._pump()
        elif kind == PLUGIN_PACKET_DATA and self.is_open:
            if sequence == self._next_in:
                self._next_in = (sequence + 1) % 32
                self._last_ack = sequence
                self._write(bytes([sequence << 3 | PLUGIN_PACKET_ACK]))
                self._frames += packet[1:]
                self._process_frames()
            elif self._last_ack is not None:
                self._write(bytes([self._last_ack << 3 | PLUGIN_PACKET_ACK]))

    def _process_frames(self):
        while len(self._frames) >= 4:
            length, endpoint = struct.unpack(">HH", self._frames[:4])
            if len(self._frames) < 4 + length:
                return
            frame, self._frames = self._frames[: 4 + length], self._frames[4 + length :]
            payload = frame[4:]
            self._frame_seen(frame)
            if endpoint == APP_MESSAGE_ENDPOINT and len(payload) >= 2:
                if payload[0] == PUSH:
                    self.send(
                        struct.pack(">HH", 2, APP_MESSAGE_ENDPOINT)
                        + bytes([ACK, payload[1]])
                    )
            elif endpoint == REMOTE_VERSION_ENDPOINT and payload[:1] == b"\x00":
                self.send(PLUGIN_PHONE_VERSION_FRAME)

    def send(self, frame):
        """Queue a framed message in chunks of the update length, at least 19."""
        size = max(self.mtu - 3 - 1, 19)
        self._chunks += [frame[i : i + size] for i in range(0, len(frame), size)]
        self._pump()

    def _pump(self):
        while len(self._inflight) < self._window and self._chunks:
            sequence = self._next_out
            self._next_out = (sequence + 1) % 32
            self._inflight.append(sequence)
            self._write(
                bytes([sequence << 3 | PLUGIN_PACKET_DATA]) + self._chunks.pop(0)
            )

    def tick(self):
        pass


class PluginService(AppService):
    """The phone's service as the plugin publishes it: its meta, its session."""

    transport = PluginPPoGATT

    def __init__(self, link, app_uuid, versions=APP_META_VERSIONS):
        super().__init__(link, app_uuid, versions)
        self.meta = PLUGIN_META

    def _on_data(self, frame):
        self.inbox(frame)  # the session answers by itself

    def send_frame(self, frame):
        """Send one framed message through the plugin's session."""
        self.link._loop.call_soon_threadsafe(self._ppog.send, frame)

    def request_reset(self):
        self.link._loop.call_soon_threadsafe(self._ppog.request_reset)


class SilentPPoGATT(PPoGATT):
    """A PPoGATT that completes the reset handshake once, then acknowledges
    no data and answers no further reset, as a phone app that hangs right
    after its service opens."""

    def _ack(self, sn):
        pass

    def receive(self, packet):
        if self.is_open:
            return
        super().receive(packet)


class SilentService(AppService):
    """An app service that opens its session and then goes silent."""

    transport = SilentPPoGATT


class AppPhone:
    """A Bumble phone hosting the system PPoGATT service and, from the
    first connection on, the services of ``apps``."""

    def __init__(
        self,
        phones,
        apps=(),
        system_meta=PPOG_FORWARD_META,
        ppogatt=FORWARD,
        versions=APP_META_VERSIONS,
        service=AppService,
        os=None,
    ):
        options = {"ppogatt": ppogatt, "forward_meta": system_meta}
        if os is not None:
            options["os"] = os
        self.phone = phones(**options)
        self.link = self.phone.link
        self.versions = versions
        self.service_class = service
        self.services = []
        self._pending = list(apps)
        power_on = self.link._power_on

        async def power_on_with_apps():
            await power_on()
            for app_uuid in self._pending:
                self._add(app_uuid)

        self.link._power_on = power_on_with_apps

    def _add(self, app_uuid):
        service = self.service_class(self.link, app_uuid, self.versions)
        service.publish()
        self.services.append(service)
        return service

    def connect(self):
        self.phone.connect()
        return self

    def publish_later(self, app_uuid, timeout=10.0):
        """Add another app service to the connected phone and tell the watch
        through Service Changed, as iOS does when an app comes back."""
        box = []

        async def add():
            service = self._add(app_uuid)
            box.append(service)
            await self.link._service_changed(
                service.service.handle, service.service.end_group_handle
            )

        self.link._run(add(), timeout)
        return box[0]

    def unpublish(self, service, timeout=10.0):
        """Remove one app service and tell the watch through Service Changed,
        as a phone app does when it closes."""

        async def remove():
            server = self.link._device.gatt_server
            start, end = service.service.handle, service.service.end_group_handle
            server.services.remove(service.service)
            server.attributes = [
                a for a in server.attributes if not start <= a.handle <= end
            ]
            server.attributes_by_handle.clear()
            await self.link._service_changed(start, end)

        self.link._run(remove(), timeout)

    def republish(self, service, timeout=10.0):
        """Remove an app service and add a new one for the same app, as a
        phone app does when its process restarts, and tell the watch through
        one Service Changed. The new service takes the same handles, so only
        the indication tells the watch that anything changed."""
        box = []

        async def replace():
            server = self.link._device.gatt_server
            start, end = service.service.handle, service.service.end_group_handle
            service._ticker.cancel()
            server.services.remove(service.service)
            server.attributes = [
                a for a in server.attributes if not start <= a.handle <= end
            ]
            server.attributes_by_handle.clear()
            self.services.remove(service)
            again = AppService(self.link, service.app_uuid, self.versions)
            again.publish()
            self.services.append(again)
            box.append(again)
            await self.link._service_changed(start, end)

        self.link._run(replace(), timeout)
        again = box[0]
        assert (again.service.handle, again.service.end_group_handle) == (
            service.service.handle,
            service.service.end_group_handle,
        )
        return again

    @property
    def pebble(self):
        return self.phone.pebble

    def watch_version(self):
        return self.phone.watch_version()


# --- The app ------------------------------------------------------------------


def _pbw_uuid(path):
    with zipfile.ZipFile(path) as bundle:
        return uuid.UUID(json.loads(bundle.read("appinfo.json"))["uuid"])


@pytest.fixture
def app_pbw():
    if not APP_PBW:
        pytest.skip("needs an app: set PPOG_APP_PBW to a .pbw")
    if not os.path.isfile(APP_PBW):
        pytest.skip(f"no app bundle at PPOG_APP_PBW={APP_PBW}")
    return APP_PBW


def _active_app(prompt):
    for line in prompt("pebble app active"):
        if m := re.match(r"app name: (.*)", line):
            return m.group(1)
    return None


def _install(dut, phone, path, prompt):
    """Install the .pbw through the phone's system session, as the Pebble
    app does, and return its UUID once the app is running and listening."""
    from libpebble2.services.install import AppInstaller

    # An app left running by an earlier test would not start again.
    phone.phone.send(APP_RUN_STATE_ENDPOINT, bytes([0x02]) + _pbw_uuid(path).bytes)
    time.sleep(2)
    logged = dut.logs.mark()
    AppInstaller(phone.pebble, path).install()
    deadline = time.monotonic() + INSTALL_S
    app_uuid = _pbw_uuid(path)
    since = phone.phone.inbox.mark()
    while time.monotonic() < deadline:
        phone.phone.send(APP_RUN_STATE_ENDPOINT, bytes([0x03]))
        try:
            state = phone.phone.inbox.wait(APP_RUN_STATE_ENDPOINT, None, 3, since)
        except WatchTimeout:
            continue
        since = phone.phone.inbox.mark()
        if state == bytes([0x01]) + app_uuid.bytes:
            _wait_listening(dut, logged)
            return app_uuid
        time.sleep(1)
    raise AssertionError("the app did not start")


def _wait_listening(dut, since):
    """The app opened its AppMessage inbox, and has had time to run its
    start-up: the system nacks a push before the inbox is open, and the app
    may answer one late while it starts."""
    seen = 0
    deadline = time.monotonic() + INSTALL_S
    while time.monotonic() < deadline:
        seen = sum(
            1 for r in dut.logs.records[since:] if re.search(INBOX_OPEN_LOG, str(r))
        )
        if seen >= INBOX_OPENS:
            time.sleep(LISTEN_SETTLE_S)
            return
        time.sleep(0.5)
    raise AssertionError("the app did not open its AppMessage inbox")


def _system_ok(dut, phone, since):
    """The system session is up and was not closed since ``since``."""
    assert phone.link.is_connected
    assert phone.watch_version() is not None
    assert dut.logs.find(SESSION_CLOSED_LOG, since) is None


def _opened_count(dut, since):
    return len(
        [r for r in dut.logs.records[since:] if re.search(SESSION_OPENED_LOG, str(r))]
    )


def _pong(phone, cookie, timeout=10.0):
    """A ping on the system session, answered with its pong."""
    since = phone.phone.inbox.mark()
    phone.phone.send(PING_ENDPOINT, _ping(cookie))
    pong = phone.phone.inbox.wait(PING_ENDPOINT, None, timeout, since)
    assert pong == bytes([0x01]) + struct.pack(">I", cookie)


def _iphone_ready(phone, watch):
    """The iPhone once its pairing is dismissed and the watch subscribed to
    ANCS and registered for AMS updates."""
    watch.close_success()
    phone.phone.ancs.wait_subscribed()
    phone.phone.ams.wait_registered()
    return phone


def _ancs_still_works(phone):
    """ANCS carries a notification while the app session is open."""
    ancs = phone.phone.ancs
    since = ancs.requests.mark()
    notification = ancs.post("Itest")
    ancs.wait_fetched(notification.uid, since=since)


# --- Baseline: what a build that refuses app services does -------------------


def test_app_service_refused_system_unaffected(dut, watch, phones):
    """With the system service and an app's both published, the app's gets
    no session and the system session works."""
    if RESTORED:
        pytest.skip("baseline behaviour")
    since = dut.logs.mark()
    phone = AppPhone(phones, [STRANGER_UUID]).connect()
    app = phone.services[0]
    dut.wait_for_log(APP_REFUSED_LOG, OPEN_S, since)
    assert not app.wait_open(QUIET_S)
    assert _opened_count(dut, since) == 1
    _system_ok(dut, phone, since)
    assert not app.inbox.received(REMOTE_VERSION_ENDPOINT)


def test_system_only_session_push_nacked(dut, prompt, watch, phones, app_pbw):
    """A system-type session is not the one a JS-free app replies on: the
    watch nacks an AppMessage pushed on it instead of delivering it."""
    phone = AppPhone(phones).connect()
    app_uuid = _install(dut, phone, app_pbw, prompt)
    phone.phone.send(APP_MESSAGE_ENDPOINT, _push(0x41, app_uuid, [(DATA_KEY, "[]")]))
    assert _reply(phone, 0x41) == NACK


def _reply(phone, transaction, timeout=10):
    return phone.phone.inbox.wait(
        APP_MESSAGE_ENDPOINT,
        lambda p: p[0] in (ACK, NACK) and p[1] == transaction,
        timeout,
    )[0]


def test_hybrid_session_runs_app(dut, prompt, watch, phones, app_pbw):
    """Control for the app tests: on a session that carries apps' messages
    the installed app runs, and an AppMessage pushed on it is Acked when it
    names the app's UUID and refused when it does not."""
    phone = AppPhone(phones, system_meta=HYBRID_META).connect()
    app_uuid = _install(dut, phone, app_pbw, prompt)
    phone.phone.send(
        APP_MESSAGE_ENDPOINT, _push(0x42, STRANGER_UUID, [(DATA_KEY, "[]")])
    )
    assert _reply(phone, 0x42) == NACK
    phone.phone.send(APP_MESSAGE_ENDPOINT, _push(0x41, app_uuid, [(DATA_KEY, "[]")]))
    assert _reply(phone, 0x41) == ACK


def test_system_endpoints_answer_on_system_session(watch, phones):
    """Control for the app-session negative tests: the frames they send
    draw answers when sent on the system session."""
    phone = AppPhone(phones).connect()
    since = phone.phone.inbox.mark()
    phone.phone.send(PING_ENDPOINT, _ping(7))
    pong = phone.phone.inbox.wait(PING_ENDPOINT, None, 10, since)
    assert pong == bytes([0x01]) + struct.pack(">I", 7)
    phone.phone.send(BLOB_DB_ENDPOINT, _blob_insert_app(STRANGER_UUID))
    phone.phone.inbox.wait(BLOB_DB_ENDPOINT, None, 10, since)


def _ping(cookie):
    return bytes([0x00]) + struct.pack(">I", cookie)


def _blob_insert_app(app_uuid):
    """A BlobDB insert into the app database, which the watch answers."""
    entry = struct.pack(
        "<16sIIBBBBBB96s", app_uuid.bytes, 0, 0, 1, 0, 5, 86, 0, 0, b"Itest"
    )
    key = app_uuid.bytes
    return (
        struct.pack("<BHB", 0x01, 0x1234, 0x02)  # insert, token, database: apps
        + struct.pack("<B", len(key))
        + key
        + struct.pack("<H", len(entry))
        + entry
    )


# --- Restored: what a build that serves app sessions does ---------------------


@restored_behaviour
def test_app_session_opens_and_delivers(dut, prompt, watch, phones, app_pbw):
    """The app's session opens, the system one stays open, and an AppMessage
    pushed on the app's session reaches the running app, which Acks it on
    that session."""
    since = dut.logs.mark()
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, [app_uuid]).connect()
    _install(dut, phone, app_pbw, prompt)
    app = phone.services[0]
    assert app.wait_open()
    assert _opened_count(dut, since) == 2
    assert app.push(1, app_uuid, [(DATA_KEY, "[]")]) == ACK
    _system_ok(dut, phone, since)


@restored_behaviour
def test_app_session_cannot_reach_system_endpoints(dut, prompt, watch, phones, app_pbw):
    """Frames for system endpoints on an app's session have no effect: each
    is answered with a Disallowed error on the meta endpoint, not by the
    endpoint."""
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, [app_uuid]).connect()
    _install(dut, phone, app_pbw, prompt)
    app = phone.services[0]
    assert app.wait_open()
    running = _active_app(prompt)
    since = app.inbox.mark()
    app.send(PING_ENDPOINT, _ping(9))
    app.send(BLOB_DB_ENDPOINT, _blob_insert_app(STRANGER_UUID))
    app.send(APP_RUN_STATE_ENDPOINT, bytes([0x01]) + STRANGER_UUID.bytes)
    time.sleep(QUIET_S)
    assert app.inbox.received(META_ENDPOINT, since) == [
        struct.pack(">BH", DISALLOWED, endpoint)
        for endpoint in (PING_ENDPOINT, BLOB_DB_ENDPOINT, APP_RUN_STATE_ENDPOINT)
    ]
    assert not app.inbox.received(PING_ENDPOINT, since)
    assert not app.inbox.received(BLOB_DB_ENDPOINT, since)
    assert not app.inbox.received(APP_RUN_STATE_ENDPOINT, since)
    assert _active_app(prompt) == running
    # The app's session still works afterwards.
    assert app.push(2, app_uuid, [(DATA_KEY, "[]")]) == ACK


@restored_behaviour
def test_app_session_refuses_other_apps_message(dut, prompt, watch, phones, app_pbw):
    """A push naming another app than the session's reaches the running app's
    inbox, where AppMessage nacks it instead of handing it to the app."""
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, [app_uuid]).connect()
    _install(dut, phone, app_pbw, prompt)
    app = phone.services[0]
    assert app.wait_open()
    assert app.push(1, OTHER_UUID, [(DATA_KEY, "[]")]) == NACK
    assert app.push(2, app_uuid, [(DATA_KEY, "[]")]) == ACK


@restored_behaviour
def test_two_app_sessions_and_system(dut, prompt, watch, phones, app_pbw):
    """Two apps' services at once, and the system's: three sessions, each
    on its own service."""
    since = dut.logs.mark()
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, [app_uuid, OTHER_UUID]).connect()
    _install(dut, phone, app_pbw, prompt)
    first, second = phone.services
    assert first.wait_open()
    assert second.wait_open()
    assert _opened_count(dut, since) == 3
    # The running app's session delivers; the other app is not running, so the
    # system nacks for it.
    assert first.push(1, app_uuid, [(DATA_KEY, "[]")]) == ACK
    assert second.push(2, OTHER_UUID, [(DATA_KEY, "[]")]) == NACK
    _system_ok(dut, phone, since)


@restored_behaviour
def test_duplicate_app_service_replaces_first(dut, prompt, watch, phones, app_pbw):
    """A second service for the same app, as iOS leaves one behind after a
    crash, replaces the first; the system session stays."""
    since = dut.logs.mark()
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, [app_uuid]).connect()
    _install(dut, phone, app_pbw, prompt)
    first = phone.services[0]
    assert first.wait_open()
    second = phone.publish_later(app_uuid)
    assert second.wait_open()
    dut.wait_for_log(DUPLICATE_LOG, OPEN_S, since)
    assert second.push(1, app_uuid, [(DATA_KEY, "[]")]) == ACK
    # The watch ignores the first service from now on.
    assert not first.is_open or first.push(2, app_uuid, [(DATA_KEY, "[]")]) is None
    assert dut.logs.find(APP_SESSION_CLOSED_LOG, since) is not None  # the first one
    assert phone.link.is_connected
    assert phone.watch_version() is not None


@restored_behaviour
def test_reversed_system_with_forward_app_session(dut, prompt, watch, phones, app_pbw):
    """The phone also runs the Pebble app over a reversed PPoGATT session while
    a third-party app's service is forward: the system session and the app
    session coexist on the one connection, each on its own service."""
    since = dut.logs.mark()
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, [app_uuid], ppogatt=REVERSED).connect()
    _install(dut, phone, app_pbw, prompt)
    app = phone.services[0]
    # The reversed (system) session and the app's forward service open as one
    # reversed and one forward session.
    assert app.wait_open()
    assert _opened_count(dut, since) == 2
    assert app.push(1, app_uuid, [(DATA_KEY, "[]")]) == ACK
    _system_ok(dut, phone, since)


@restored_behaviour
def test_app_session_answers_version_request(dut, prompt, watch, phones, app_pbw):
    """The watch asks the app's own session for the phone app's version on
    opening it, and takes the answer: the version endpoint (0x11) runs on the
    app session as it does on the system's."""
    app_uuid = _pbw_uuid(app_pbw)
    since = dut.logs.mark()
    phone = AppPhone(phones, [app_uuid]).connect()
    _install(dut, phone, app_pbw, prompt)
    app = phone.services[0]
    assert app.wait_open()
    # The version request arrives on the app session, not just the system's.
    assert app.inbox.received(REMOTE_VERSION_ENDPOINT)
    # The watch takes the phone app's answer (the AppService replies to it).
    dut.wait_for_log(r"Phone app: plf=0x1, capabilities=0x20", 10, since)


@restored_behaviour
def test_app_meta_versions_zero_to_one_accepted(dut, watch, phones):
    """A phone app's plugin announces PPoGATT versions [0, 1], as the one
    that serves its apps does: the watch speaks version 1, so the range
    covers it and the app's session opens."""
    since = dut.logs.mark()
    phone = AppPhone(phones, [STRANGER_UUID], versions=(0, 1)).connect()
    assert phone.services[0].wait_open()
    assert _opened_count(dut, since) == 2
    assert dut.logs.find(r"Failed handling PPoGATT meta", since) is None
    _system_ok(dut, phone, since)


@restored_behaviour
def test_plugin_v1_handshake(dut, prompt, watch, phones, app_pbw):
    """The plugin's own bytes, not the harness's PPoGATT: its meta [1, 1] and
    session type 0, its reset complete with windows [4, 4], its version
    answer and its AppMessage push are accepted, and the push is Acked on the
    same session. Then its reset request, which carries no serial, restarts
    the session and the session works again."""
    if _pbw_uuid(app_pbw) != LUPED_UUID:
        pytest.skip("PPOG_APP_PBW is not the app the plugin's bytes name")
    since = dut.logs.mark()
    phone = AppPhone(phones, [LUPED_UUID], service=PluginService).connect()
    _install(dut, phone, app_pbw, prompt)
    app = phone.services[0]
    assert app.meta == PLUGIN_META
    assert app.wait_open()
    assert _opened_count(dut, since) == 2
    assert dut.logs.find(r"Failed handling PPoGATT meta", since) is None
    # The watch started the session; the plugin answered with its windows.
    assert app._ppog.sent[0] == PLUGIN_RESET_COMPLETE
    # The watch took windows [4, 4] and speaks version 1 on this session.
    dut.wait_for_log(r"Vers: 1 TXW: 4 RXW: 4\)", 10, since)
    # The version request came in, and the plugin's reply went out as sent.
    assert app.inbox.received(REMOTE_VERSION_ENDPOINT) == [b"\x00"]
    sent = b"".join(p[1:] for p in app._ppog.sent if p[0] & 0b111 == PLUGIN_PACKET_DATA)
    assert PLUGIN_PHONE_VERSION_FRAME in sent
    dut.wait_for_log(r"Phone app: plf=0x1, capabilities=0x20", 10, since)
    # The plugin's push for Luped is Acked on this session.
    mark = app.inbox.mark()
    app.send_frame(PLUGIN_PUSH_FRAME)
    reply = app.inbox.wait(
        APP_MESSAGE_ENDPOINT,
        lambda p: p[:2] == bytes([ACK, PLUGIN_PUSH_TRANSACTION]),
        10,
        mark,
    )
    assert reply == bytes([ACK, PLUGIN_PUSH_TRANSACTION])
    _system_ok(dut, phone, since)
    # The plugin's own reset request: the session starts over and still works.
    mark = app.inbox.mark()
    written = len(app._ppog.sent)
    app.request_reset()
    deadline = time.monotonic() + OPEN_S
    while time.monotonic() < deadline:
        after = app._ppog.sent[written:]
        if PLUGIN_RESET_REQUEST in after and PLUGIN_RESET_COMPLETE in after:
            break
        time.sleep(0.1)
    # The watch answered the request with its reset complete, to which the
    # plugin replied with its own.
    after = app._ppog.sent[written:]
    assert after[0] == PLUGIN_RESET_REQUEST
    assert after[1] == PLUGIN_RESET_COMPLETE
    assert app.wait_open()
    app.send_frame(PLUGIN_PUSH_FRAME)
    app.inbox.wait(
        APP_MESSAGE_ENDPOINT,
        lambda p: p[:2] == bytes([ACK, PLUGIN_PUSH_TRANSACTION]),
        10,
        mark,
    )
    _system_ok(dut, phone, since)


# --- Android: app services and the reversed system session ------------------


@restored_behaviour
def test_reversed_system_app_service_added_after_link(
    dut, prompt, watch, phones, app_pbw
):
    """With a reversed system session and no app service, the app's service
    added after the link is up (through Service Changed) opens an app session
    that Acks a push; removing the service closes it while the system session
    stays up, and adding it again opens a fresh session."""
    since = dut.logs.mark()
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, ppogatt=REVERSED).connect()
    _install(dut, phone, app_pbw, prompt)
    app = phone.publish_later(app_uuid)
    assert app.wait_open()
    assert _opened_count(dut, since) == 2
    assert app.push(1, app_uuid, [(DATA_KEY, "[]")]) == ACK
    # Removing the service closes the app session; the system one stays up.
    phone.unpublish(app)
    dut.wait_for_log(APP_SESSION_CLOSED_LOG, OPEN_S, since)
    _system_ok(dut, phone, since)
    # A new service opens a new app session.
    again = phone.publish_later(app_uuid)
    assert again.wait_open()
    assert again.push(2, app_uuid, [(DATA_KEY, "[]")]) == ACK
    _system_ok(dut, phone, since)


@restored_behaviour
def test_forward_two_app_services_one_removed(dut, prompt, watch, phones, app_pbw):
    """Two app services on a forward system session, the second added later:
    removing one closes only its session, and the other and the system carry
    on."""
    since = dut.logs.mark()
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, [app_uuid]).connect()
    _install(dut, phone, app_pbw, prompt)
    first = phone.services[0]
    assert first.wait_open()
    assert first.push(1, app_uuid, [(DATA_KEY, "[]")]) == ACK
    second = phone.publish_later(OTHER_UUID)
    assert second.wait_open()
    assert _opened_count(dut, since) == 3
    # The other app is not running, so the system nacks for it.
    assert second.push(2, OTHER_UUID, [(DATA_KEY, "[]")]) == NACK
    phone.unpublish(second)
    dut.wait_for_log(APP_SESSION_CLOSED_LOG, OPEN_S, since)
    assert first.push(3, app_uuid, [(DATA_KEY, "[]")]) == ACK
    _system_ok(dut, phone, since)


@restored_behaviour
def test_misbehaving_app_service_stalls_system_unaffected(dut, phones):
    """An app service that opens but then acknowledges nothing is reset until
    it stalls; the BLE link and the system session, answering a ping before
    and after, are left untouched."""
    since = dut.logs.mark()
    phone = AppPhone(phones, [STRANGER_UUID], service=SilentService).connect()
    app = phone.services[0]
    assert app.wait_open()
    assert _opened_count(dut, since) == 2
    _pong(phone, 1)
    dut.wait_for_log(r"App service not responding, stalled", STALL_S, since)
    assert phone.link.is_connected
    _system_ok(dut, phone, since)
    _pong(phone, 2)


@restored_behaviour
def test_stalled_app_service_republished_opens_again(dut, phones):
    """The incident: a phone app stops answering until the watch's client
    for its service stalls, then its process restarts and publishes the
    service again at the same handles. A session opens on the new service
    within 3 minutes, and the link and the system session stay up."""
    since = dut.logs.mark()
    phone = AppPhone(phones, [STRANGER_UUID], service=SilentService).connect()
    silent = phone.services[0]
    assert silent.wait_open()
    _pong(phone, 1)
    dut.wait_for_log(r"App service not responding, stalled", STALL_S, since)
    app = phone.republish(silent)
    assert app.wait_open(REOPEN_S)
    # The app is not installed, so the system nacks for it: the session
    # carries data both ways.
    assert app.push(1, STRANGER_UUID, [(DATA_KEY, "[]")]) == NACK
    assert phone.link.is_connected
    _system_ok(dut, phone, since)
    _pong(phone, 2)


# --- iPhone: app services beside ANCS and AMS -------------------------------


@restored_behaviour
def test_iphone_forward_app_session_ancs(dut, prompt, watch, phones, app_pbw):
    """On an iPhone with a forward system service, an app service opens beside
    ANCS and AMS: a push is Acked on it, and a notification posted on ANCS
    still draws the watch's fetch of it."""
    since = dut.logs.mark()
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, [app_uuid], os=IOS).connect()
    _iphone_ready(phone, watch)
    _install(dut, phone, app_pbw, prompt)
    app = phone.services[0]
    assert app.wait_open()
    assert app.push(1, app_uuid, [(DATA_KEY, "[]")]) == ACK
    _ancs_still_works(phone)
    _system_ok(dut, phone, since)


@restored_behaviour
def test_iphone_reversed_system_forward_app_session_ancs(
    dut, prompt, watch, phones, app_pbw
):
    """An iPhone whose Pebble app runs over a reversed PPoGATT session also
    hosts a forward app service and ANCS and AMS: all three work at once."""
    since = dut.logs.mark()
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, [app_uuid], ppogatt=REVERSED, os=IOS).connect()
    _iphone_ready(phone, watch)
    _install(dut, phone, app_pbw, prompt)
    app = phone.services[0]
    assert app.wait_open()
    assert _opened_count(dut, since) == 2
    assert app.push(1, app_uuid, [(DATA_KEY, "[]")]) == ACK
    _ancs_still_works(phone)
    _system_ok(dut, phone, since)


@restored_behaviour
def test_iphone_stale_duplicate_app_service_replaced(
    dut, prompt, watch, phones, app_pbw
):
    """Two services for the same app, as iOS leaves one behind after a crash:
    the newer one works, the older is dropped, and the system session and ANCS
    are unaffected."""
    since = dut.logs.mark()
    app_uuid = _pbw_uuid(app_pbw)
    phone = AppPhone(phones, [app_uuid], os=IOS).connect()
    _iphone_ready(phone, watch)
    _install(dut, phone, app_pbw, prompt)
    first = phone.services[0]
    assert first.wait_open()
    second = phone.publish_later(app_uuid)
    assert second.wait_open()
    dut.wait_for_log(DUPLICATE_LOG, OPEN_S, since)
    assert second.push(1, app_uuid, [(DATA_KEY, "[]")]) == ACK
    # The watch ignores the first service from now on.
    assert not first.is_open or first.push(2, app_uuid, [(DATA_KEY, "[]")]) is None
    assert dut.logs.find(APP_SESSION_CLOSED_LOG, since) is not None
    _ancs_still_works(phone)
    _system_ok(dut, phone, since)
