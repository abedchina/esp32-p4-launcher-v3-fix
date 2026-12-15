# BLE UART on the board's own Bluetooth: talk to the board from a phone app.
# Two services at once, so any app finds its own:
#   Nordic UART (6E400001...)  Serial Bluetooth Terminal, nRF Connect, Bluefruit Connect
#   HM-10 (FFE0 / FFE1)        the "Arduino Bluetooth" apps made for an HM-10 module
#   from ble_uart import BLEUART
#   u = BLEUART(name="P4-Abed")
#   u.on_rx(lambda data: print("got", data))     # or: data = u.read()
#   u.write("hello\n")
import bluetooth
from ble_advertising import advertising_payload

_IRQ_CENTRAL_CONNECT = const(1)
_IRQ_CENTRAL_DISCONNECT = const(2)
_IRQ_GATTS_WRITE = const(3)
_IRQ_MTU_EXCHANGED = const(21)

_F_RW = bluetooth.FLAG_WRITE | bluetooth.FLAG_WRITE_NO_RESPONSE

_UART_UUID = bluetooth.UUID("6E400001-B5A3-F393-E0A9-E50E24DCCA9E")
_UART_TX = (bluetooth.UUID("6E400003-B5A3-F393-E0A9-E50E24DCCA9E"), bluetooth.FLAG_READ | bluetooth.FLAG_NOTIFY)
_UART_RX = (bluetooth.UUID("6E400002-B5A3-F393-E0A9-E50E24DCCA9E"), _F_RW)
_UART_SERVICE = (_UART_UUID, (_UART_TX, _UART_RX))

_HM10_UUID = bluetooth.UUID(0xFFE0)
_HM10_CHAR = (bluetooth.UUID(0xFFE1), bluetooth.FLAG_READ | bluetooth.FLAG_NOTIFY | _F_RW)   # in and out
_HM10_SERVICE = (_HM10_UUID, (_HM10_CHAR,))


class BLEUART:
    def __init__(self, ble=None, name="P4-UART", rxbuf=512):
        self._ble = ble or bluetooth.BLE()
        self._ble.active(True)
        self._ble.irq(self._irq)
        ((self._tx, self._rx), (self._hm,)) = self._ble.gatts_register_services((_UART_SERVICE, _HM10_SERVICE))
        self._conns = {}                    # conn -> bytes per notification (MTU - 3)
        self._buf = bytearray()
        self._max = rxbuf
        self._handler = None
        self._name = name
        self._payload = advertising_payload(name=name)
        self._resp = advertising_payload(services=[_UART_UUID, _HM10_UUID])[3:]   # no flags in the scan response
        self._advertise()

    def _irq(self, event, data):
        if event == _IRQ_CENTRAL_CONNECT:
            self._conns[data[0]] = 20
        elif event == _IRQ_CENTRAL_DISCONNECT:
            self._conns.pop(data[0], None)
            self._advertise()
        elif event == _IRQ_MTU_EXCHANGED:
            conn, mtu = data
            if conn in self._conns:
                self._conns[conn] = max(20, min(240, mtu - 3))
        elif event == _IRQ_GATTS_WRITE:
            conn, h = data
            if h == self._rx or h == self._hm:
                self._buf += self._ble.gatts_read(h)
                if len(self._buf) > self._max:
                    self._buf = self._buf[-self._max:]
                if self._handler:
                    self._handler(self.read())

    def _advertise(self, interval_us=200_000):
        self._ble.gap_advertise(interval_us, adv_data=self._payload, resp_data=self._resp)

    def on_rx(self, handler):
        self._handler = handler

    def any(self):
        return len(self._buf)

    def read(self, n=None):
        if n is None or n >= len(self._buf):
            d = bytes(self._buf)
            self._buf = bytearray()
        else:
            d = bytes(self._buf[:n])
            self._buf = self._buf[n:]
        return d

    def write(self, data):
        if isinstance(data, str):
            data = data.encode()
        for c, size in tuple(self._conns.items()):
            for i in range(0, len(data), size):
                part = data[i:i + size]
                for h in (self._tx, self._hm):  # the app listens on the one it knows
                    try:
                        self._ble.gatts_notify(c, h, part)
                    except OSError:         # the phone left in the meantime
                        pass

    def is_connected(self):
        return len(self._conns) > 0

    def close(self):
        for c in tuple(self._conns):
            self._ble.gap_disconnect(c)
        self._conns.clear()
        self._ble.gap_advertise(None)
