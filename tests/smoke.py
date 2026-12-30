import argparse
import array
import json
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import wave
from pathlib import Path

RATES = {8000: 125, 12000: 122, 16000: 119, 24000: 116, 44100: 11, 48000: 112}
GROUP = "239.255.53.17"


def read_pcm(path):
    with wave.open(str(path), "rb") as source:
        assert source.getnchannels() == 1 and source.getsampwidth() == 2
        return source.getframerate(), source.readframes(source.getnframes())


def send_rtp(sock, destination, rate, ssrc, index, data, extended=False):
    header = struct.pack("!BBHII", 0xB1 if extended else 0x80, RATES[rate],
                         (65534 + index) & 0xFFFF, (0xFFFFFF00 + index * (rate // 100)) & 0xFFFFFFFF,
                         ssrc)
    if extended:
        header += struct.pack("!IHHI", 55, 0xBEEF, 1, 123)
    samples = array.array("h")
    samples.frombytes(data)
    if sys.byteorder == "little":
        samples.byteswap()
    sock.sendto(header + samples.tobytes() + (b"\x00\x02" if extended else b""), destination)


def multicast_socket():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 0)
    return sock


def test(binary, recordings, http_port, rtp_port):
    web = Path(__file__).resolve().parents[1] / "web"
    base = f"http://127.0.0.1:{http_port}"
    destination = GROUP, rtp_port

    def get(path):
        with urllib.request.urlopen(base + path, timeout=2) as reply:
            return reply.headers, reply.read()

    def status():
        data = json.loads(get("/api/channels")[1])
        assert data["audio_rate"] == 16000 and len(data["channels"]) == 2
        return data["channels"]

    with tempfile.TemporaryDirectory() as temporary:
        reference = []
        for index, recording in enumerate(recordings):
            output = Path(temporary) / f"decoded-{index}.wav"
            subprocess.run([binary, "decode", recording, output], check=True)
            rate, pcm = read_pcm(output)
            assert rate == 16000 and len(pcm) > 32000 and any(pcm)
            reference.append(pcm)
        fixtures = [read_pcm(recording) for recording in recordings]
        assert fixtures[0][0] == 8000 and fixtures[1][0] == 48000

        command = [binary, "serve", "--web-dir", str(web), "--interface", "127.0.0.1",
                   "--http-port", str(http_port), "--rtp-port", str(rtp_port),
                   "--channel", f"First,{GROUP},101,14236000", "--channel", f"Second,{GROUP},102"]
        with subprocess.Popen(command) as service, multicast_socket() as sock:
            try:
                for _ in range(30):
                    try:
                        assert b"FreeDV Receiver" in get("/")[1]
                        break
                    except urllib.error.URLError:
                        if service.poll() is not None:
                            raise
                        time.sleep(0.1)
                else:
                    raise AssertionError("HTTP startup timed out")
                assert b"pollStatus" in get("/app.js")[1]
                assert b".channel" in get("/style.css")[1]
                assert not any(channel["active"] for channel in status())
                try:
                    get("/api/audio/0?since=bad")
                except urllib.error.HTTPError as error:
                    assert error.code == 400
                else:
                    raise AssertionError("Invalid cursor was accepted")

                output = [bytearray(), bytearray()]
                synchronized = [False, False]
                cursors = [0, 0]
                frames = [len(pcm) // (rate // 100 * 2) for rate, pcm in fixtures]
                start = time.monotonic()
                for index in range(max(frames)):
                    for channel, (rate, pcm) in enumerate(fixtures):
                        size = rate // 100 * 2
                        if index < frames[channel]:
                            send_rtp(sock, destination, rate, 101 + channel, index,
                                     pcm[index * size: (index + 1) * size], index == 0)
                    if index % 12 == 0 or index + 1 == max(frames):
                        for channel, measurement in enumerate(status()):
                            synchronized[channel] |= measurement["sync"]
                            headers, pcm = get(f"/api/audio/{channel}?since={cursors[channel]}")
                            assert int(headers["X-PCM-Start"]) == cursors[channel]
                            cursors[channel] = int(headers["X-PCM-Next"])
                            output[channel].extend(pcm)
                    time.sleep(max(0, start + (index + 1) / 100 - time.monotonic()))
                for channel, measurement in enumerate(status()):
                    assert synchronized[channel] and measurement["end_of_over"] > 0, measurement
                    assert measurement["packets"] == frames[channel], measurement
                    assert measurement["missing"] == measurement["late"] == measurement["invalid"] == 0
                    headers, pcm = get(f"/api/audio/{channel}?since={cursors[channel]}")
                    output[channel].extend(pcm)
                    assert len(output[channel]) == 2 * measurement["speech_samples"] and any(output[channel])
                    print(f'{measurement["input_rate"]} Hz RTP -> {measurement["speech_samples"]} speech samples')
                assert output[0] == reference[0], "8 kHz RTP output differs from offline decoding"
                assert abs(len(output[1]) - len(reference[1])) < 3200
                time.sleep(2.1)
                assert not any(channel["active"] or channel["sync"] for channel in status())
                assert not get("/api/audio/0?since=0")[1]
                silence = bytes(160)
                for index in (0, 2, 2, 40):
                    send_rtp(sock, destination, 8000, 101, index, silence)
                sock.sendto(b"\x80", destination)
                send_rtp(sock, destination, 8000, 999, 0, silence)
                time.sleep(0.08)
                first, second = status()
                assert first["missing"] == 38 and first["late"] == 1 and first["resets"] == 2, first
                assert first["packets"] == frames[0] + 3 and second["packets"] == frames[1]
                assert first["invalid"] == second["invalid"] == 1
                print("Passed multicast isolation, RTP wrap/extension/padding, packet loss, idle and HTTP checks")
            finally:
                service.terminate()
                assert service.wait(timeout=5) == 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("wav_8k")
    parser.add_argument("wav_48k")
    parser.add_argument("--http-port", type=int, default=18088)
    parser.add_argument("--rtp-port", type=int, default=15004)
    args = parser.parse_args()
    test(args.binary, [args.wav_8k, args.wav_48k], args.http_port, args.rtp_port)
