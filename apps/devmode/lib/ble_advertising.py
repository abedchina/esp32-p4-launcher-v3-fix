# Helpers for BLE advertising payloads (as in MicroPython's examples):
#   payload = advertising_payload(name="P4", services=[bluetooth.UUID(0x181A)])
#   ble.gap_advertise(100_000, payload)
#   decode_name(adv_data), decode_services(adv_data)
import struct
import bluetooth

_ADV_TYPE_FLAGS = const(0x01)
_ADV_TYPE_NAME = const(0x09)
_ADV_TYPE_UUID16_COMPLETE = const(0x3)
_ADV_TYPE_UUID32_COMPLETE = const(0x5)
_ADV_TYPE_UUID128_COMPLETE = const(0x7)
_ADV_TYPE_UUID16_MORE = const(0x2)
_ADV_TYPE_UUID32_MORE = const(0x4)
_ADV_TYPE_UUID128_MORE = const(0x6)
_ADV_TYPE_APPEARANCE = const(0x19)
_ADV_TYPE_MANUFACTURER = const(0xFF)


def advertising_payload(limited_disc=False, br_edr=False, name=None, services=None, appearance=0,
                        manufacturer=None):
    payload = bytearray()

    def _append(adv_type, value):
        nonlocal payload
        payload += struct.pack("BB", len(value) + 1, adv_type) + value

    _append(_ADV_TYPE_FLAGS, struct.pack("B", (0x01 if limited_disc else 0x02) + (0x18 if br_edr else 0x04)))
    if name:
        _append(_ADV_TYPE_NAME, name if isinstance(name, bytes) else name.encode())
    if services:
        for uuid in services:
            b = bytes(uuid)
            if len(b) == 2:
                _append(_ADV_TYPE_UUID16_COMPLETE, b)
            elif len(b) == 4:
                _append(_ADV_TYPE_UUID32_COMPLETE, b)
            elif len(b) == 16:
                _append(_ADV_TYPE_UUID128_COMPLETE, b)
    if appearance:
        _append(_ADV_TYPE_APPEARANCE, struct.pack("<h", appearance))
    if manufacturer:
        _append(_ADV_TYPE_MANUFACTURER, bytes(manufacturer))
    if len(payload) > 31:
        raise ValueError("advertising payload too large (max 31 bytes): put services in resp_data")
    return payload


def decode_field(payload, adv_type):
    i = 0
    result = []
    while i + 1 < len(payload):
        if payload[i] == 0:
            break
        if payload[i + 1] == adv_type:
            result.append(payload[i + 2:i + payload[i] + 1])
        i += 1 + payload[i]
    return result


def decode_name(payload):
    n = decode_field(payload, _ADV_TYPE_NAME) or decode_field(payload, 0x08)
    return str(n[0], "utf-8") if n else ""


def decode_services(payload):
    services = []
    for t in (_ADV_TYPE_UUID16_COMPLETE, _ADV_TYPE_UUID16_MORE):
        for u in decode_field(payload, t):
            services.append(bluetooth.UUID(struct.unpack("<h", u)[0] & 0xFFFF))
    for t in (_ADV_TYPE_UUID32_COMPLETE, _ADV_TYPE_UUID32_MORE):
        for u in decode_field(payload, t):
            services.append(bluetooth.UUID(bytes(u)))
    for t in (_ADV_TYPE_UUID128_COMPLETE, _ADV_TYPE_UUID128_MORE):
        for u in decode_field(payload, t):
            services.append(bluetooth.UUID(bytes(u)))
    return services
