"""Exercise the render server over its actual inherited descriptors (macOS)."""
import fcntl
import mmap
import os
from pathlib import Path
import select
import socket
import struct
import tempfile
import unittest

SERVER = os.environ.get('GCRS_SERVER', str(Path(__file__).resolve().parents[3] / 'build_cycles_release/bin/godot-cycles-server'))
RECORD = struct.Struct('<IIQQQQIIIIII192s')
FRAME = 128 * 128 * 16
(HELLO, CAPS, DEVICE, READY, RENDER, STARTED, PROGRESS, PAUSE, PAUSED, RESUME, RESUMED,
 CANCEL, CANCELED, FINISHED, FAILED, SHUTDOWN, BYE, ERROR, VIEWPORT, PREVIEW, CONSUMED,
 VIEW_CAMERA, LIGHTMAP, FULL_DIFFUSE, FULL_COMBINED, DIRECTIONAL, SHADOWMASK, PROBES) = range(1, 29)


def snapshot(width, height, output=0, transparent=0, threshold=0, camera_only=False):
    identity = (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0)
    settings = struct.pack('<6IfI', width, height, output, 4, 0, transparent, threshold, 0)
    camera = struct.pack('<12fI6f', *identity, 0, 1, 1, 0.05, 4000, 0, 0)
    if camera_only:
        return settings + camera
    world = struct.pack('<15f4xQ', 2.5, 0.25, 0.125, *identity, 0)
    return settings + camera + world + bytes(5 * 4)


def lightmap(direct=1, indirect=1, bounces=2, floor_color=(1, 0.02, 0.02), x=1):
    # Two separated atlas rectangles: red floor and black wall. Sun points
    # down, so the wall is lit only by diffuse bounce from the floor.
    pack = struct.pack
    identity = (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0)
    blob = bytearray(snapshot(36, 18)[:-20])
    struct.pack_into('<I', blob, 12, bounces)
    struct.pack_into('<3f', blob, 108, 0, 0, 0)
    blob += pack('<I', 2)
    for color in (floor_color, (0, 0, 0)):
        blob += pack('<21f4x5Q6If4x', *color, 1, 0, 0, 0, 0, 1, 0, 1,
                     0, 0, 0, 0, 1.5, 0, 1, 1, 0, 0, *([0] * 11), -1)
    sun = (1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0, 0)
    blob += pack('<I16fI5fIIff', 1, *sun, 1, 1, 1, 3.14159265, 0, 0, 0, 0, 1, 1, 1, 1, direct, indirect)
    blob += pack('<I', 2)
    for i in range(2):
        blob += pack('<16f3I', *identity, 1, 1, 1, 1, i, i, i + 1)
    blob += pack('<II', 2, 0)
    for i, normal in enumerate(((0, 1, 0), (0, 0, 1))):
        blob += pack('<QIII', i + 1, 0, 0, 4)
        for u, v in ((0, 0), (1, 0), (1, 1), (0, 1)):
            pos = (2 * u - 1, 0, 2 - 2 * v) if not i else (2 * u - 1, 2 * v, 0)
            blob += pack('<18f', *pos, *normal, u, v, u, v, 0, 0, 0, 0, 1, 1, 1, 1)
        blob += pack('<7I', 6, 0, 1, 2, 0, 2, 3)
    blob += pack('<9I', 2, x, 1, 16, 16, 19, 1, 16, 16)
    return blob


class ServiceTest(unittest.TestCase):
    def setUp(self):
        self.channel, peer = socket.socketpair()
        self.addCleanup(self.channel.close)
        self.channel.settimeout(30)
        with peer, tempfile.TemporaryFile() as buffer:
            buffer.truncate(256 << 20)
            self.frame = mmap.mmap(buffer.fileno(), FRAME)
            self.addCleanup(self.frame.close)
            sources = [fcntl.fcntl(fd, fcntl.F_DUPFD_CLOEXEC, 5) for fd in (peer.fileno(), buffer.fileno())]
            try:
                actions = [(os.POSIX_SPAWN_DUP2, fd, dest) for dest, fd in enumerate(sources, 3)]
                self.pid = os.posix_spawn(SERVER, [SERVER, '--serve'], os.environ, file_actions=actions)
            finally:
                for fd in sources:
                    os.close(fd)
        self.addCleanup(self.reap)

    def reap(self):
        self.channel.close()
        watcher = select.kqueue()
        try:
            if os.waitpid(self.pid, os.WNOHANG)[0] == 0:
                ev = select.kevent(self.pid, filter=select.KQ_FILTER_PROC, flags=select.KQ_EV_ADD, fflags=select.KQ_NOTE_EXIT)
                try:
                    exited = watcher.control([ev], 1, 10)
                except ProcessLookupError:
                    exited = True
                if not exited:
                    os.kill(self.pid, 9)
                os.waitpid(self.pid, 0)
                self.assertTrue(exited, 'Server did not exit on channel closure')
        finally:
            watcher.close()

    def send(self, kind, job=0, device=0, samples=0, version=8, scene=1, revision=1, size=0, reuse=0):
        data = RECORD.pack(0x53524347, version, 123, job, scene, revision, kind, 208, device, samples, reuse, size, b'')
        self.channel.sendall(data[:17])
        self.channel.sendall(data[17:])

    def receive(self):
        data = bytearray()
        while len(data) < RECORD.size:
            block = self.channel.recv(RECORD.size - len(data))
            self.assertTrue(block, 'Unexpected server exit')
            data.extend(block)
        result = RECORD.unpack(data)
        self.assertEqual(result[:2], (0x53524347, 8))
        return result

    def expect(self, kind, job=0):
        while True:
            message = self.receive()
            if message[6] != PROGRESS or kind == PROGRESS:
                break
        self.assertEqual((message[2], message[3], message[6]), (123, job, kind), message[-1])
        return message

    def connect(self):
        self.send(HELLO)
        self.expect(HELLO)
        self.send(CAPS)
        devices = []
        while True:
            message = self.receive()
            if message[6] == READY:
                break
            self.assertEqual(message[6], DEVICE)
            devices.append(message[8])
        self.assertIn(1, devices)
        return devices

    def test_invalid_version(self):
        self.send(HELLO, version=5)
        self.assertEqual(self.receive()[6], ERROR)
        self.assertEqual(self.channel.recv(1), b'')

    def test_reject_incomplete_snapshot_without_losing_connection(self):
        self.connect()
        for job, size in enumerate([0, 7, (256 << 20) + 1], 1):
            self.send(RENDER, job, 1, 8, scene=42, revision=job, size=size)
            self.expect(FAILED, job)
        self.send(RENDER, 4, 1, 8)
        self.expect(STARTED, 4)
        self.expect(FINISHED, 4)

    def test_offline_settings_and_buffer_ownership(self):
        self.connect()

        def submit(job, width=97, height=53, output=0, transparent=0, threshold=0, revision=None):
            scene = snapshot(width, height, output, transparent, threshold)
            self.frame[:len(scene)] = scene
            self.send(RENDER, job, 1, 4, scene=42, revision=revision or job, size=len(scene))

        for job, invalid in enumerate([dict(width=0), dict(height=4097), dict(output=17),
                                       dict(threshold=float('nan')), dict(transparent=2)], 1):
            submit(job, **invalid)
            self.assertEqual(self.expect(FAILED, job)[4:6], (42, job))
        submit(6)
        self.expect(STARTED, 6)
        self.assertEqual(self.expect(FINISHED, 6)[11], 97 * 53 * 16)
        for index in (0, 97 * 53 - 1):
            self.assertEqual(struct.unpack_from('<4f', self.frame, index * 16), (2.5, 0.25, 0.125, 1))
        submit(7, revision=6)
        self.expect(FAILED, 7)
        submit(8, width=53, height=97, transparent=1)
        self.expect(STARTED, 8)
        self.assertEqual(self.expect(FINISHED, 8)[11], 53 * 97 * 16)
        self.assertEqual(struct.unpack_from('<4f', self.frame), (0, 0, 0, 0))

    def test_viewport_requires_scene_and_combined_pass(self):
        self.connect()
        self.send(VIEWPORT, 1, 1, 1)
        self.expect(FAILED, 1)
        scene = snapshot(16, 8, output=10)
        self.frame[:len(scene)] = scene
        self.send(VIEWPORT, 2, 1, 1, scene=42, size=len(scene))
        self.expect(FAILED, 2)

    def test_viewport_backpressure_and_camera_revisions(self):
        self.connect()

        def submit(job, kind, data, samples=1):
            self.frame[:len(data)] = data
            self.send(kind, job, 1, samples, scene=42, revision=job, size=len(data))

        def command(kind, job, revision=None):
            self.send(kind, job, scene=42, revision=revision or job)

        camera = snapshot(75, 43, camera_only=True)
        submit(1, VIEW_CAMERA, camera)
        self.expect(FAILED, 1)
        submit(2, VIEWPORT, snapshot(113, 67), 65536)
        self.expect(STARTED, 2)
        preview = self.expect(PREVIEW, 2)
        self.assertEqual(preview[11], 113 * 67 * 8)
        self.assertEqual(struct.unpack_from('<4e', self.frame), (2.5, 0.25, 0.125, 1))
        self.assertEqual(preview[8], 0)
        command(CONSUMED, 2)
        second = self.expect(PREVIEW, 2)
        self.assertEqual(second[8], 1)
        self.assertEqual(struct.unpack_from('<4e', self.frame, second[11]), (2.5, 0.25, 0.125, 1))
        command(CONSUMED, 2, revision=1)
        command(CANCEL, 2)
        self.expect(CANCELED, 2)
        submit(3, VIEW_CAMERA, camera + b'!')
        self.expect(FAILED, 3)
        submit(4, VIEW_CAMERA, camera)
        self.expect(STARTED, 4)
        self.assertEqual(self.expect(PREVIEW, 4)[11], 75 * 43 * 8)
        self.assertEqual(struct.unpack_from('<4e', self.frame, (75 * 43 - 1) * 8), (2.5, 0.25, 0.125, 1))
        command(CONSUMED, 2)
        while select.select([self.channel], [], [], 0.1)[0]:
            self.assertEqual(self.receive()[6], PROGRESS, 'Stale ack released current frame')
        command(CONSUMED, 4)
        self.assertEqual(self.expect(FINISHED, 4)[11], 0)
        submit(5, RENDER, snapshot(55, 31))
        self.expect(STARTED, 5)
        self.assertEqual(self.expect(FINISHED, 5)[11], 55 * 31 * 16)

    def test_bake_batch_rejects_stale_or_malformed_updates(self):
        self.connect()
        full = lightmap()
        page = full[:32] + full[-36:]
        def submit(job, payload, valid=False, scene=42, reuse=1):
            self.frame[:len(payload)] = payload
            self.send(LIGHTMAP, job, 1, 4, scene=scene, revision=job, size=len(payload), reuse=reuse)
            self.expect(STARTED if valid else FAILED, job)
            if valid:
                return self.frame[:self.expect(FINISHED, job)[11]]
        submit(1, page)
        reference = submit(2, full, True, reuse=0)
        submit(3, page, scene=43)
        submit(4, page[:-1])
        submit(5, page + b'!')
        submit(6, page, reuse=2)
        self.assertEqual(submit(7, page, True), reference)
        changed = submit(8, page[:32] + struct.pack('<9I', 2, 2, 1, 13, 15, 0, 0, 0, 0), True)
        self.assertEqual(struct.unpack_from('<f', changed, (8 * 36 + 26) * 16 + 12)[0], 0)
        self.assertEqual(struct.unpack_from('<f', changed, (8 * 36 + 8) * 16 + 12)[0], 1)

    def test_lightmap_direct_indirect_and_coverage(self):
        self.connect()
        def bake(job, **settings):
            data = lightmap(**settings)
            self.frame[:len(data)] = data
            self.send(LIGHTMAP, job, 1, 32, scene=42, revision=job, size=len(data))
            self.expect(STARTED, job)
            self.assertEqual(self.expect(FINISHED, job)[11], 36 * 18 * 16)
            def pixel(x, y):
                return struct.unpack_from('<4f', self.frame, 16 * (y * 36 + x))
            self.assertEqual(pixel(18, 8), (0, 0, 0, 0))
            self.assertEqual(pixel(8, 8)[3], 1)
            self.assertEqual(pixel(26, 3)[3], 1)
            return pixel(8, 8), pixel(26, 3)

        floor, wall = bake(1, bounces=0, floor_color=(0, 0, 0))
        for channel in floor[:3]:
            self.assertAlmostEqual(channel, 1, delta=0.03)
        self.assertLess(max(wall[:3]), 0.01)
        floor, wall = bake(2, direct=0)
        self.assertLess(max(floor[:3]), 0.01)
        self.assertGreater(wall[0], 0.04)
        self.assertGreater(wall[0], 4 * wall[1])
        floor, wall = bake(3, indirect=0)
        self.assertGreater(floor[1], 0.9)
        self.assertLess(max(wall[:3]), 0.01)
        floor, wall = bake(4)
        self.assertGreater(floor[2], 0.9)
        self.assertGreater(wall[0], 0.04)

    def test_surface_material_emission_and_fixed_camera(self):
        self.connect()
        def surface(job, mode, lateral, projection, metallic):
            data = lightmap(bounces=1, floor_color=(0.8, 0.1, 0.04))
            # Look down at the floor. Translation changes perspective rays but
            # leaves the orthographic viewing direction unchanged.
            struct.pack_into('<12fI', data, 32, 1, 0, 0, lateral, 0, 0, 1, 2, 0, -1, 0, 1, projection)
            material = 108 + struct.calcsize('<15f4xQ') + 4
            struct.pack_into('<5f', data, material + 16, 0, 0, 0.25, metallic, 0.45)
            data[-16:] = bytes(16)  # The wall participates but receives no atlas pixels.
            self.frame[:len(data)] = data
            self.send(mode, job, 1, 16, scene=42, revision=job, size=len(data))
            self.expect(STARTED, job)
            self.expect(FINISHED, job)
            self.assertEqual(struct.unpack_from('<4f', self.frame, 16 * (8 * 36 + 26)), (0, 0, 0, 0))
            return struct.unpack_from('<4f', self.frame, 16 * (8 * 36 + 8))

        diffuse = surface(1, FULL_DIFFUSE, 0, 0, 0)
        self.assertGreater(diffuse[0], 0.6)
        self.assertLess(diffuse[1], 0.15)
        self.assertAlmostEqual(diffuse[2], 0.29, delta=0.03)
        metal = surface(2, FULL_DIFFUSE, 0, 0, 1)
        self.assertLess(metal[0], 0.01)
        self.assertAlmostEqual(metal[2], 0.25, delta=0.01)
        front = surface(3, FULL_COMBINED, 0, 0, 1)
        side = surface(4, FULL_COMBINED, 3, 0, 1)
        self.assertGreater(front[0], side[0] + 0.2)
        ortho = surface(5, FULL_COMBINED, 0, 1, 1)
        shifted = surface(6, FULL_COMBINED, 3, 1, 1)
        self.assertGreater(ortho[0], side[0] + 0.2)
        self.assertAlmostEqual(ortho[0], shifted[0], delta=0.01)

    def test_directional_mask_and_probe_transport(self):
        devices = self.connect()
        job = 0

        def submit(kind, data, device=1, samples=16, invalid=False):
            nonlocal job
            job += 1
            self.frame[:len(data)] = data
            self.send(kind, job, device, samples, scene=42, revision=job, size=len(data))
            if invalid:
                self.expect(FAILED, job)
                return
            self.expect(STARTED, job)
            size = self.expect(FINISHED, job)[11]
            return list(struct.iter_unpack('<4f', self.frame[:size]))

        empty = lightmap()
        empty[-32:] = bytes(32)
        submit(DIRECTIONAL, empty, invalid=True)
        too_large = lightmap()
        struct.pack_into('<II', too_large, 0, 4096, 4096)
        submit(DIRECTIONAL, too_large, invalid=True)
        sky = snapshot(9, 2) + struct.pack('<I6f', 2, 0, 0, 0, 5, 1, 0)
        submit(PROBES, sky[:-1], invalid=True)
        for device in devices:
            with self.subTest(device=device):
                values = submit(PROBES, sky, device, 256)
                self.assertEqual(len(values), 18)
                for i in (0, 9):
                    for c, expected in enumerate((2.5, 0.25, 0.125)):
                        self.assertAlmostEqual(values[i][c] * 0.886227, expected, delta=0.005)
                    self.assertLess(max(abs(v) for rgb in values[i + 1:i + 9] for v in rgb[:3]), 0.005)

                data = lightmap(bounces=0)
                data[-16:] = bytes(16)  # wall is resident but belongs to another page
                values = submit(DIRECTIONAL, data, device)
                self.assertEqual(len(values), 4 * 36 * 18)
                base, y, z, x = values[8 * 36 + 8::36 * 18]
                self.assertEqual(values[8 * 36 + 26], (0, 0, 0, 0))
                self.assertAlmostEqual(base[0] + y[0], 1, delta=0.03)
                self.assertGreater(y[0], 0.65)
                self.assertLess(max(abs(x[0]), abs(z[0])), 0.04)
                # Rotate the sun toward +X. A normal-only reconstruction would miss this.
                sun = 184 + 2 * struct.calcsize('<21f4x5Q6If4x') + 4
                struct.pack_into('<12f', data, sun, .8, 0, .6, 0, -.6, 0, .8, 0, 0, -1, 0, 0)
                values = submit(DIRECTIONAL, data, device, 64)
                base, y, z, x = values[8 * 36 + 8::36 * 18]
                self.assertAlmostEqual(base[0] + y[0], 0.8, delta=0.04)
                self.assertGreater(x[0], 0.23)
                self.assertLess(abs(z[0]), 0.04)

                # Turn wall into a half-width horizontal occluder 1 unit above floor.
                mask = lightmap(direct=0)
                mask[-16:] = bytes(16)
                for i, (u, v) in enumerate(((0, 0), (1, 0), (1, 1), (0, 1))):
                    struct.pack_into('<6f', mask, len(mask) - 36 - 28 - (4 - i) * 72,
                                     u - 1, 1, 2 - 2 * v, 0, 1, 0)
                def visibility():
                    pixels = submit(SHADOWMASK, mask, device, 64)
                    return pixels[8 * 36 + 4][0], pixels[8 * 36 + 13][0]
                dark, clear = visibility()
                self.assertLess(dark, 0.02)
                self.assertGreater(clear, 0.98)
                # Finite angular diameter must produce a penumbra, not a hard cutoff.
                struct.pack_into('<f', mask, sun + 72, 0.6)
                soft = submit(SHADOWMASK, mask, device, 128)
                self.assertTrue(any(0.08 < soft[8 * 36 + x][0] < 0.92 for x in range(7, 11)))
                struct.pack_into('<f', mask, sun + 72, 0.0)
                second = 184 + struct.calcsize('<21f4x5Q6If4x')
                struct.pack_into('<f', mask, second + 12, 0.5)
                struct.pack_into('<f', mask, sun - 12, 0.0)  # blend, not opaque
                self.assertAlmostEqual(visibility()[0], 0.5, delta=0.17)

                bounce = lightmap(direct=0)
                values = submit(DIRECTIONAL, bounce, device, 64)
                base, y, z, x = values[3 * 36 + 26::36 * 18]
                self.assertGreater(base[0] + z[0], 0.04)
                self.assertLess(y[0], 0)
                struct.pack_into('<II', bounce, 0, 9, 2)
                data = bounce[:-36] + struct.pack('<I6f', 2, 0, .4, 1, 0, 100, 1)
                values = submit(PROBES, data, device, 1024)
                self.assertGreater(values[0][0], 0.1)
                self.assertGreater(values[0][0], 4 * values[0][1])
                self.assertLess(values[1][0], -0.05)
                self.assertLess(values[9][0], 0.01)

    def test_cancel_probe_batch_then_reuse(self):
        self.connect()
        data = snapshot(9, 512) + struct.pack('<I', 512) + bytes(12 * 512)
        self.frame[:len(data)] = data
        self.send(PROBES, 1, 1, 2048, scene=42, revision=1, size=len(data))
        self.expect(STARTED, 1)
        self.send(CANCEL, 1, scene=42, revision=1)
        self.expect(CANCELED, 1)
        self.send(RENDER, 2, 1, 1)
        self.expect(STARTED, 2)
        self.assertEqual(self.expect(FINISHED, 2)[11], FRAME)

    def test_lightmap_bounds_cancel_and_reuse(self):
        self.connect()
        for job, x in ((1, 0xffffffff), (2, 1)):
            data = lightmap(x=x)
            self.frame[:len(data)] = data
            self.send(LIGHTMAP, job, 1, 65536, scene=42, revision=job, size=len(data))
            self.expect(FAILED if job == 1 else STARTED, job)
        self.send(CANCEL, 2, scene=42, revision=2)
        self.expect(CANCELED, 2)
        self.send(RENDER, 3, 1, 1)
        self.expect(STARTED, 3)
        self.assertEqual(self.expect(FINISHED, 3)[11], FRAME)

    def test_controls_and_frame(self):
        devices = self.connect()
        self.send(RENDER, 1, 99, 1)
        self.expect(FAILED, 1)
        self.send(RENDER, 2, 1, 65537)
        self.expect(FAILED, 2)
        self.send(RENDER, 3, 1, 65536)
        self.expect(STARTED, 3)
        self.send(RENDER, 4, 1, 1)
        self.expect(FAILED, 4)
        self.send(PAUSE, 3)
        self.expect(PAUSED, 3)
        self.assertFalse(select.select([self.channel], [], [], 0.15)[0])
        self.send(RESUME, 3)
        self.expect(RESUMED, 3)
        self.assertGreater(self.expect(PROGRESS, 3)[10], 0)
        self.send(CANCEL, 3)
        self.expect(CANCELED, 3)
        for job, device in enumerate(devices, 5):
            self.send(RENDER, job, device, 128)
            self.send(CANCEL, 3)  # stale command must not cancel the next job
            self.expect(STARTED, job)
            self.assertEqual(self.expect(FINISHED, job)[11], FRAME)
            red = struct.unpack_from('<ffff', self.frame, (44 * 128 + 50) * 16)
            gray = struct.unpack_from('<ffff', self.frame, (115 * 128 + 115) * 16)
            self.assertGreater(red[0] - red[1], 0.5)
            self.assertAlmostEqual(gray[0], 0.6, delta=0.1)
            self.assertAlmostEqual(gray[3], 1)
        self.send(SHUTDOWN)
        self.expect(BYE)
        self.assertEqual(self.channel.recv(1), b'')

    def test_peer_exit_while_paused(self):
        self.connect()
        self.send(RENDER, 1, 1, 65536)
        self.send(PAUSE, 1)
        self.expect(STARTED, 1)
        self.expect(PAUSED, 1)
        self.channel.close()


if __name__ == '__main__':
    unittest.main()
