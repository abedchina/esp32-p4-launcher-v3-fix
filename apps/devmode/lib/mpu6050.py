# MPU6050 / GY-521 accelerometer + gyroscope (I2C 0x68, 0x69 with AD0 high).
#   from machine import I2C
#   from mpu6050 import MPU6050
#   imu = MPU6050(I2C(0))
#   print(imu.accel(), imu.gyro(), imu.temperature())
import math


class MPU6050:
    def __init__(self, i2c, addr=0x68):
        self.i2c = i2c
        self.addr = addr
        i2c.writeto_mem(addr, 0x6B, b"\x00")    # wake up
        i2c.writeto_mem(addr, 0x1C, b"\x00")    # accel +-2 g
        i2c.writeto_mem(addr, 0x1B, b"\x00")    # gyro +-250 deg/s

    def _read(self):
        b = self.i2c.readfrom_mem(self.addr, 0x3B, 14)
        v = []
        for i in range(0, 14, 2):
            x = b[i] << 8 | b[i + 1]
            v.append(x - 65536 if x & 0x8000 else x)
        return v

    def accel(self):
        """(x, y, z) in g"""
        v = self._read()
        return (v[0] / 16384, v[1] / 16384, v[2] / 16384)

    def gyro(self):
        """(x, y, z) in deg/s"""
        v = self._read()
        return (v[4] / 131, v[5] / 131, v[6] / 131)

    def temperature(self):
        return self._read()[3] / 340 + 36.53

    def tilt(self):
        """(roll, pitch) in degrees, from gravity"""
        ax, ay, az = self.accel()
        roll = math.degrees(math.atan2(ay, az))
        pitch = math.degrees(math.atan2(-ax, math.sqrt(ay * ay + az * az)))
        return roll, pitch

    def get_values(self):
        v = self._read()
        return {"AcX": v[0], "AcY": v[1], "AcZ": v[2], "Tmp": v[3] / 340 + 36.53,
                "GyX": v[4], "GyY": v[5], "GyZ": v[6]}
