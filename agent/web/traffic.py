"""Network traffic in and out, measured in the background for the status shown."""
import threading
import time

from .network import ether_interfaces, wifi_interfaces
from .util import read_text


class NetTraffic:
    """Received/sent bit rate of the wired and Wi-Fi interfaces, sampled in the background."""

    def __init__(self, interval=2.0):
        self.interval = interval
        self.rx = self.tx = None

    @staticmethod
    def _counters():
        rx = tx = 0
        for name in ether_interfaces() + wifi_interfaces():
            base = "/sys/class/net/%s/statistics/" % name
            rx += int(read_text(base + "rx_bytes", "0").strip() or 0)
            tx += int(read_text(base + "tx_bytes", "0").strip() or 0)
        return rx, tx, time.monotonic()

    def _loop(self):
        last = self._counters()
        while True:
            time.sleep(self.interval)
            cur = self._counters()
            dt = cur[2] - last[2]
            if dt > 0:
                self.rx = max(0, cur[0] - last[0]) * 8 / dt
                self.tx = max(0, cur[1] - last[1]) * 8 / dt
            last = cur

    def start(self):
        threading.Thread(target=self._loop, daemon=True).start()

    def link(self):
        """The fastest wired link's speed in Mbit/s, 0 without one."""
        speeds = [int(read_text("/sys/class/net/%s/speed" % n, "0").strip() or 0) for n in ether_interfaces()]
        return max([s for s in speeds if s > 0] or [0])

    def text(self):
        if self.rx is None:
            return "measuring..."
        link = self.link()
        text = "%s in, %s out" % (mbit(self.rx), mbit(self.tx))
        if link:
            text += " (%d Mbit/s link)" % link
            # NDI arrives in bursts well above its average: from about 70 % the audio, which waits behind the
            # video in the same connection, starts to arrive late and cut out (seen on a Pi 3's 100 Mbit/s port).
            if max(self.rx, self.tx) > 0.7 * link * 1e6:
                text += " – close to the link limit: expect audio dropouts and dropped frames (send a smaller stream)"
        elif any(read_text("/sys/class/net/%s/operstate" % n).strip() == "up" for n in wifi_interfaces()):
            text += " (over Wi-Fi)"
        return text


def mbit(bps):
    return "%.1f Mbit/s" % (bps / 1e6) if bps >= 1e5 else "%.0f kbit/s" % (bps / 1e3)


TRAFFIC = NetTraffic()
