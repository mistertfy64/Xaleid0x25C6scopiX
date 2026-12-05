"""Raspberry Pi hardware support for Vital Sign Monitor gateway.

Wiring (Raspberry Pi Zero 2 W, 40-pin header):
  DHT11:
    Pin 1  (3.3V)    -> VCC
    Pin 7  (GPIO 4)  -> DATA
    Pin 9  (GND)     -> GND

  HC-SR04 + 3.3V/5V Level Shifter:
    Pin 2  (5V)      -> VCC / HV
    Pin 6  (GND)     -> GND
    Pin 16 (GPIO 23) -> TRIG
    Pin 18 (GPIO 24) -> ECHO (through level shifter)
    Pin 17 (3.3V)    -> LV

  Servo #1:
    Pin 32 (GPIO 12) -> PWM signal (0 deg idle, 90 deg when object <= 20 cm)
"""
import math
import os
import threading
import time
from typing import Callable, Optional


DHT11_GPIO = 4
DHT11_MIN_INTERVAL_SECONDS = 2.0
DHT11_MAX_STALE_SECONDS = 15.0
DHT11_RETRIES = 3
DHT11_RETRY_DELAY_SECONDS = 0.2

HCSR04_TRIG_GPIO = 23
HCSR04_ECHO_GPIO = 24
HCSR04_MAX_DISTANCE_M = 2.0

SERVO_GPIO = 12
SERVO_IDLE_ANGLE = 0.0
SERVO_ACTIVE_ANGLE = 90.0
PROXIMITY_THRESHOLD_CM = float(os.environ.get("VSM_PROXIMITY_THRESHOLD_CM", "20.0"))
SERVO_HOLD_SECONDS = float(os.environ.get("VSM_SERVO_HOLD_SECONDS", "3.0"))
SERVO_POLL_INTERVAL_SECONDS = 0.1
SERVO_SETTLE_SECONDS = 0.4
SERVO_MIN_PULSE_MS = float(os.environ.get("VSM_SERVO_MIN_PULSE_MS", "0.5"))
SERVO_MAX_PULSE_MS = float(os.environ.get("VSM_SERVO_MAX_PULSE_MS", "2.5"))


def _is_valid_number(value, low, high) -> bool:
    if value is None or isinstance(value, bool):
        return False
    try:
        numeric = float(value)
    except (TypeError, ValueError):
        return False
    return math.isfinite(numeric) and low <= numeric <= high


class DHT11Reader:
    """Thread-safe DHT11 reader with rate limiting, retries, and graceful fallback."""

    def __init__(
        self,
        gpio_pin: int = DHT11_GPIO,
        min_interval_seconds: float = DHT11_MIN_INTERVAL_SECONDS,
        max_stale_seconds: float = DHT11_MAX_STALE_SECONDS,
        retries: int = DHT11_RETRIES,
        retry_delay_seconds: float = DHT11_RETRY_DELAY_SECONDS,
        device=None,
        clock: Callable[[], float] = time.monotonic,
        sleep: Callable[[float], None] = time.sleep,
    ):
        self.gpio_pin = gpio_pin
        self.min_interval_seconds = min_interval_seconds
        self.max_stale_seconds = max_stale_seconds
        self.retries = max(1, retries)
        self.retry_delay_seconds = retry_delay_seconds
        self._device = device
        self._unavailable = False
        self._lock = threading.Lock()
        self._clock = clock
        self._sleep = sleep
        self._last_read_at: Optional[float] = None
        self._last_value: tuple[Optional[float], Optional[float]] = (None, None)

    def _ensure_device(self) -> bool:
        if self._device is not None:
            return True
        if self._unavailable:
            return False
        try:
            import board
            import adafruit_dht

            pin = getattr(board, f"D{self.gpio_pin}", None)
            if pin is None:
                raise RuntimeError(f"board does not provide D{self.gpio_pin}")
            try:
                self._device = adafruit_dht.DHT11(pin)
            except (RuntimeError, OSError, NotImplementedError, ValueError):
                # Fallback when libgpiod_pulsein is unavailable on the host OS.
                self._device = adafruit_dht.DHT11(pin, use_pulseio=False)
            return True
        except (ImportError, OSError, RuntimeError, NotImplementedError, ValueError) as error:
            self._unavailable = True
            print(f"DHT11 unavailable on GPIO {self.gpio_pin}; using None: {error}")
            return False

    def read(self) -> tuple[Optional[float], Optional[float]]:
        """Return (temperature_c, humidity_pct) or (None, None) if unavailable."""
        with self._lock:
            if not self._ensure_device():
                return None, None

            now = self._clock()
            if (
                self._last_read_at is not None
                and now - self._last_read_at < self.min_interval_seconds
            ):
                return self._last_value

            for attempt in range(self.retries):
                try:
                    raw_temp = self._device.temperature
                    raw_humidity = self._device.humidity
                except RuntimeError:
                    # Transient timing/checksum errors are normal for DHT11.
                    if attempt + 1 < self.retries and self.retry_delay_seconds > 0:
                        self._sleep(self.retry_delay_seconds)
                    continue
                except (OSError, ValueError) as error:
                    print(f"DHT11 read error on GPIO {self.gpio_pin}: {error}")
                    break

                if _is_valid_number(raw_temp, -10.0, 60.0) and _is_valid_number(
                    raw_humidity, 0.0, 100.0
                ):
                    value = (round(float(raw_temp), 1), round(float(raw_humidity), 1))
                    self._last_value = value
                    self._last_read_at = self._clock()
                    return value

                if attempt + 1 < self.retries and self.retry_delay_seconds > 0:
                    self._sleep(self.retry_delay_seconds)

            now = self._clock()
            if (
                self._last_read_at is not None
                and now - self._last_read_at <= self.max_stale_seconds
            ):
                return self._last_value
            return None, None

    def close(self) -> None:
        with self._lock:
            device = self._device
            self._device = None
        if device is not None and hasattr(device, "exit"):
            try:
                device.exit()
            except Exception:
                pass


class ProximityServoController:
    """Monitors HC-SR04 distance and rotates Servo #1 from 0 deg to 90 deg.

    When an object is detected within `threshold_cm` (default 20 cm), the servo
    moves to `active_angle` (90 deg). Once the object leaves (> `threshold_cm`),
    the servo holds at 90 deg for `hold_seconds` (3 s) before returning to
    `idle_angle` (0 deg) and detaching PWM to prevent jitter.
    """

    def __init__(
        self,
        trig_pin: int = HCSR04_TRIG_GPIO,
        echo_pin: int = HCSR04_ECHO_GPIO,
        servo_pin: int = SERVO_GPIO,
        threshold_cm: float = PROXIMITY_THRESHOLD_CM,
        idle_angle: float = SERVO_IDLE_ANGLE,
        active_angle: float = SERVO_ACTIVE_ANGLE,
        hold_seconds: float = SERVO_HOLD_SECONDS,
        poll_interval_seconds: float = SERVO_POLL_INTERVAL_SECONDS,
        settle_seconds: float = SERVO_SETTLE_SECONDS,
        max_distance_m: float = HCSR04_MAX_DISTANCE_M,
        min_pulse_ms: float = SERVO_MIN_PULSE_MS,
        max_pulse_ms: float = SERVO_MAX_PULSE_MS,
        detach_on_idle: bool = True,
        read_distance_cm: Optional[Callable[[], Optional[float]]] = None,
        set_angle: Optional[Callable[[float], None]] = None,
        detach_servo: Optional[Callable[[], None]] = None,
        clock: Callable[[], float] = time.monotonic,
    ):
        self.trig_pin = trig_pin
        self.echo_pin = echo_pin
        self.servo_pin = servo_pin
        self.threshold_cm = threshold_cm
        self.idle_angle = idle_angle
        self.active_angle = active_angle
        self.hold_seconds = hold_seconds
        self.poll_interval_seconds = poll_interval_seconds
        self.settle_seconds = settle_seconds
        self.max_distance_m = max_distance_m
        self.min_pulse_ms = min_pulse_ms
        self.max_pulse_ms = max_pulse_ms
        self.detach_on_idle = detach_on_idle

        self._read_distance_cm_cb = read_distance_cm
        self._set_angle_cb = set_angle
        self._detach_servo_cb = detach_servo
        self._clock = clock

        self._sensor = None
        self._servo = None
        self._thread: Optional[threading.Thread] = None
        self._stop_event = threading.Event()
        self._lock = threading.Lock()

        self.current_angle: float = idle_angle
        self.last_distance_cm: Optional[float] = None
        self._last_detected_at: Optional[float] = None
        self._detach_at: Optional[float] = None

    def _init_hardware(self) -> bool:
        if self._read_distance_cm_cb is not None and self._set_angle_cb is not None:
            return True
        try:
            from gpiozero import AngularServo, DistanceSensor

            self._sensor = DistanceSensor(
                echo=self.echo_pin,
                trigger=self.trig_pin,
                max_distance=self.max_distance_m,
                queue_len=3,
                partial=True,
            )
            self._servo = AngularServo(
                self.servo_pin,
                min_angle=0,
                max_angle=180,
                min_pulse_width=self.min_pulse_ms / 1000.0,
                max_pulse_width=self.max_pulse_ms / 1000.0,
                initial_angle=self.idle_angle,
            )
            if self.detach_on_idle:
                self._detach_at = self._clock() + self.settle_seconds
            return True
        except Exception as error:
            self._close_hardware()
            print(
                f"HC-SR04/Servo unavailable (TRIG=GPIO{self.trig_pin}, "
                f"ECHO=GPIO{self.echo_pin}, SERVO=GPIO{self.servo_pin}): {error}"
            )
            return False

    def _read_distance_cm(self) -> Optional[float]:
        if self._read_distance_cm_cb is not None:
            return self._read_distance_cm_cb()
        if self._sensor is None:
            return None
        try:
            distance_m = self._sensor.distance
        except Exception:
            return None
        if distance_m is None or not math.isfinite(distance_m):
            return None
        return round(float(distance_m) * 100.0, 1)

    def _apply_angle(self, angle: float) -> None:
        if self._set_angle_cb is not None:
            self._set_angle_cb(angle)
        elif self._servo is not None:
            self._servo.angle = angle

    def _apply_detach(self) -> None:
        if self._detach_servo_cb is not None:
            self._detach_servo_cb()
        elif self._servo is not None:
            self._servo.detach()

    def step(self, distance_cm: Optional[float], now: Optional[float] = None) -> float:
        """Evaluate one distance sample and update servo position if needed."""
        timestamp = self._clock() if now is None else now
        with self._lock:
            self.last_distance_cm = distance_cm
            detected = (
                _is_valid_number(distance_cm, 0.001, self.max_distance_m * 100.0)
                and float(distance_cm) <= self.threshold_cm
            )

            if detected:
                self._last_detected_at = timestamp
                self._detach_at = None
                if self.current_angle != self.active_angle:
                    self._apply_angle(self.active_angle)
                    self.current_angle = self.active_angle
                    print(
                        f"HC-SR04 detected object at {float(distance_cm):.1f} cm "
                        f"(<= {self.threshold_cm:.1f} cm); servo -> {self.active_angle:.0f} deg"
                    )
            elif (
                self.current_angle != self.idle_angle
                and self._last_detected_at is not None
                and timestamp - self._last_detected_at >= self.hold_seconds
            ):
                self._apply_angle(self.idle_angle)
                self.current_angle = self.idle_angle
                self._last_detected_at = None
                if self.detach_on_idle:
                    self._detach_at = timestamp + self.settle_seconds
                print(
                    f"HC-SR04 clear for {self.hold_seconds:.1f} s; "
                    f"servo -> {self.idle_angle:.0f} deg"
                )
            elif (
                self.detach_on_idle
                and self.current_angle == self.idle_angle
                and self._detach_at is not None
                and timestamp >= self._detach_at
            ):
                self._apply_detach()
                self._detach_at = None

            return self.current_angle

    def _run_loop(self) -> None:
        while not self._stop_event.is_set():
            distance_cm = self._read_distance_cm()
            self.step(distance_cm)
            self._stop_event.wait(self.poll_interval_seconds)

    def start(self) -> bool:
        """Initialize HC-SR04 + Servo and launch the background monitor thread."""
        if self._thread is not None and self._thread.is_alive():
            return True
        if not self._init_hardware():
            return False
        self._stop_event.clear()
        self._thread = threading.Thread(
            target=self._run_loop,
            name="vsm-proximity-servo",
            daemon=True,
        )
        self._thread.start()
        print(
            f"HC-SR04 (TRIG=GPIO{self.trig_pin}, ECHO=GPIO{self.echo_pin}) + "
            f"Servo (GPIO{self.servo_pin}) active: "
            f"<= {self.threshold_cm:.1f} cm -> {self.active_angle:.0f} deg "
            f"(hold {self.hold_seconds:.1f} s)"
        )
        return True

    def _close_hardware(self) -> None:
        if self._servo is not None:
            try:
                if self.current_angle != self.idle_angle:
                    self._servo.angle = self.idle_angle
                    time.sleep(self.settle_seconds)
                self._servo.detach()
                self._servo.close()
            except Exception:
                pass
            self._servo = None
        if self._sensor is not None:
            try:
                self._sensor.close()
            except Exception:
                pass
            self._sensor = None

    def stop(self) -> None:
        """Stop the background monitor thread and release GPIO resources."""
        self._stop_event.set()
        if self._thread is not None:
            self._thread.join(timeout=2.0)
            self._thread = None
        self._close_hardware()


if __name__ == "__main__":
    # Standalone hardware bench test on Raspberry Pi Zero 2 W:
    #   python gateway/pi_hardware.py
    dht = DHT11Reader()
    controller = ProximityServoController()
    controller.start()
    try:
        print("Running Pi hardware bench test (Ctrl+C to stop)...")
        while True:
            temp_c, humidity = dht.read()
            print(
                f"DHT11(GPIO{DHT11_GPIO}): temp={temp_c} C, humidity={humidity} % | "
                f"HC-SR04: {controller.last_distance_cm} cm | "
                f"Servo(GPIO{SERVO_GPIO}): {controller.current_angle:.0f} deg"
            )
            time.sleep(2.0)
    except KeyboardInterrupt:
        pass
    finally:
        controller.stop()
        dht.close()
