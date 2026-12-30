import json
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

from smoke import multicast_socket, read_pcm, send_rtp


def request(base, path, frequency=None):
    options = {}
    if frequency is not None:
        options = {"data": str(frequency).encode(), "headers": {"Content-Type": "application/json"}}
    with urllib.request.urlopen(urllib.request.Request(base + path, **options), timeout=2) as reply:
        return reply.read(), reply.headers


def test(binary, recording, http_port, rtp_port):
    base = f"http://127.0.0.1:{http_port}"
    group = "239.255.53.18"
    web = Path(__file__).resolve().parents[1] / "web"
    args = [binary, "serve", "--web-dir", str(web), "--interface", "lo",
            "--http-port", str(http_port), "--rtp-port", str(rtp_port),
            "--dial-radio", "mock.local", "--tune-program", "/usr/bin/true"]
    rate, pcm = read_pcm(recording)
    assert rate == 8000
    first_hz, second_hz = 14236000, 7180000

    def dial(frequency):
        return json.loads(request(base, "/api/dial", frequency)[0])["channels"][0]

    with subprocess.Popen(args) as service, multicast_socket() as sock:
        try:
            for _ in range(30):
                try:
                    assert json.loads(request(base, "/api/channels")[0])["dial_enabled"]
                    break
                except urllib.error.URLError:
                    if service.poll() is not None:
                        raise
                    time.sleep(0.1)
            else:
                raise AssertionError("HTTP startup timed out")
            first = dial(first_hz)
            assert dial(first_hz)["ssrc"] == first["ssrc"]
            time.sleep(0.26)
            second = dial(second_hz)
            assert second["ssrc"] != first["ssrc"] and second["frequency_hz"] == second_hz
            try:
                dial(0)
            except urllib.error.HTTPError as error:
                assert error.code == 400
            else:
                raise AssertionError("Invalid dial frequency was accepted")

            size = rate // 100 * 2
            output = bytearray()
            cursor = 0
            started = time.monotonic()
            for index in range(350):
                send_rtp(sock, (group, rtp_port), rate, first["ssrc"], index,
                         pcm[index * size: (index + 1) * size])
                if index % 20 == 0:
                    assert dial(first_hz)["ssrc"] == first["ssrc"]
                    assert dial(second_hz)["packets"] == 0
                    data, headers = request(base, f"/api/dial/audio/{first_hz}?since={cursor}")
                    output.extend(data)
                    cursor = int(headers["X-PCM-Next"])
                time.sleep(max(0, started + (index + 1) / 100 - time.monotonic()))
            assert any(output) and dial(first_hz)["speech_samples"] > 16000
            assert request(base, f"/api/dial/audio/{second_hz}?since=0")[0] == b""
            for _ in range(4):
                time.sleep(1.8)
                assert dial(second_hz)["ssrc"] == second["ssrc"]
            try:
                request(base, f"/api/dial/audio/{first_hz}")
            except urllib.error.HTTPError as error:
                assert error.code == 404
            else:
                raise AssertionError("Inactive dial channel did not expire")
            assert dial(first_hz)["ssrc"] != first["ssrc"]
            print("Passed dial retune, sharing, stream isolation, decoded audio and lease expiry")
        finally:
            service.terminate()
            assert service.wait(timeout=5) == 0


if __name__ == "__main__":
    test(sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]))
