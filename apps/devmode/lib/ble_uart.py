# BLE UART (Nordic UART Service) on the board's own Bluetooth: talk to the board from a
# phone app (Serial Bluetooth Terminal, nRF Connect, Bluefruit Connect ...).
#   from ble_uart import BLEUART
#   u = BLEUART(name="P4-Abed")
#   u.on_rx(lambda data: print("got", data))     # or: data = u.read()
#   u.write("hello\n")
import bluetooth
from ble_advertising import advertising_payload

_IRQ_CENTRAL_CONNECT = const(1)
_IRQ_CENTRAL_DISCONNECT = const(2)
_IRQ_GATTS_WRITE = const(3)

_UART_UUID = bluetooth.UUID("6E400001-B5A3-F393-E0A9-E50E24DCCA9E")
_UART_TX = (bluetooth.UUID("6E400003-B5A3-F393-E0A9-E50E24DCCA9E"), bluetooth.FLAG_READ | bluetooth.FLAG_NOTIFY)
_UART_RX = (bluetooth.UUID("6E400002-B5A3-F393-E0A9-E50E24DCCA9E"),
            bluetooth.FLAG_WRITE | bluetooth.FLAG_WRITE_NO_RESPONSE)
_UART_SERVICE = (_UART_UUID, (_UART_TX, _UART_RX))


class BLEUART:
    def __init__(self, ble=None, name="P4-UART", rxbuf=512):
        self._ble = ble or bluetooth.BLE()
        self._ble.active(True)
        self._ble.irq(self._irq)
        ((self._tx, self._rx),) = self._ble.gatts_register_services((_UART_SERVICE,))
        self._conns = set()
        self._buf = bytearray()
        self._max = rxbuf
        self._handler = None
        self._name = name
        self._payload = advertising_payload(name=name)
        self._resp = advertising_payload(services=[_UART_UUID])[3:]   # no flags in the scan response
        self._advertise()

    def _irq(self, event, data):
        if event == _IRQ_CENTRAL_CONNECT:
            self._conns.add(data[0])
        elif event == _IRQ_CENTRAL_DISCONNECT:
            self._conns.discard(data[0])
            self._advertise()
        elif event == _IRQ_GATTS_WRITE:
            conn, h = data
            if h == self._rx:
                d = self._ble.gatts_read(self._rx)
                self._buf += d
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
        for i in range(0, len(data), 180):
            for c in self._conns:
                self._ble.gatts_notify(c, self._tx, data[i:i + 180])

    def is_connected(self):
        return len(self._conns) > 0

    def close(self):
        for c in self._conns:
            self._ble.gap_disconnect(c)
        self._conns.clear()
        self._ble.gap_advertise(None)
