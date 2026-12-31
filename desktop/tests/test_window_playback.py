# SPDX-License-Identifier: GPL-3.0-or-later
"""Manager lifecycle without a host audio session or an actual guest."""
import os
from pathlib import Path
import runpy
import stat
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parents[1]


class WindowPlaybackTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.enterContext(mock.patch.dict(os.environ, {}, clear=True))
        self.manager = runpy.run_path(str(HERE / 'app-services.py'))['Services'](self.root, None, None)
        self.addCleanup(self.manager.close)
        self.manager.box.mkdir(parents=True, mode=0o700)
        (self.manager.box / 'active').touch(mode=0o600)
        os.mkfifo(self.manager.box / 'tray-events', 0o600)
        self.manager.workers = ()
        self.manager.volume = mock.Mock()
        self.a = self.make('123')
        self.b = self.make('456')

    def make(self, ident):
        portal = self.root / ident
        portal.mkdir(mode=0o755)
        return SimpleNamespace(app_id=ident, portal=portal, host_pid=None,
                               client=SimpleNamespace(pid=1245), meta={})

    def attach(self, inst, pid):
        self.manager.window(inst, pid)
        return self.manager.routes[inst.app_id]

    def test_endpoints(self):
        a = self.attach(self.a, 320)
        b = self.attach(self.b, 321)
        self.assertEqual(len({a.name, b.name, self.manager.playback.name}), 3)
        self.assertEqual(stat.S_IMODE(a.box.stat().st_mode), 0o700)
        self.assertTrue(stat.S_ISFIFO((a.box/'playback').stat().st_mode))
        for name in (a.box, a.box/'active'):
            self.assertEqual(os.getxattr(name, 'user.idroid.owner'), struct.pack('<II', 501, 20))
        self.assertEqual((a.box/'active').read_bytes(), b'320\n')
        self.assertFalse((a.box/'playback-ready').exists())
        self.manager.remove(self.a)
        self.assertFalse(a.box.exists())
        self.assertTrue(b.box.exists())

    def test_relaunch(self):
        route = self.attach(self.a, 300)
        before = route.name
        f = os.open(route.box/'playback', os.O_RDONLY|os.O_NONBLOCK)
        self.addCleanup(os.close, f)
        mark = route.box/'playback-ready'
        mark.touch(mode=0o600)
        mark.write_bytes(b'v1\n')
        self.assertTrue(os.path.samestat(os.fstat(f), route._ready()))
        self.manager.window(self.a, 300)
        self.assertTrue(os.path.samestat(os.fstat(f), route._ready()))
        self.manager.window(self.a, 305)
        self.assertFalse(mark.exists())
        self.assertEqual((route.box/'active').read_bytes(), b'305\n')
        self.assertFalse(os.path.samestat(os.fstat(f), (route.box/'playback').stat()))
        self.assertEqual(route.name, before)

    def test_stale_marker(self):
        route = self.attach(self.a, 300)
        mark = route.box/'playback-ready'
        mark.touch(mode=0o600)
        mark.write_bytes(b'v1\n')
        (route.box/'active').write_bytes(b'301\n')
        self.assertIsNone(route._ready())
        (route.box/'active').unlink()
        (route.box/'active').symlink_to(mark)
        with self.assertRaises(OSError):
            route._ready()

    def test_unavailable_reader(self):
        route = self.attach(self.a, 300)
        self.manager.playback.prepare = mock.Mock()
        with mock.patch.object(route, "acquire", return_value=False):
            env = {'PULSE_SOURCE': 'chosen-input'}
            self.manager.prepare(self.a, env)
            self.manager.playback.prepare.assert_called_once()
            self.assertEqual(env['PULSE_SOURCE'], 'chosen-input')
            self.assertFalse(route.box.exists())
            self.assertNotIn(self.a.app_id, self.manager.routes)

    def live(self):
        route = self.attach(self.a, 300)
        self.a.service_token = 'a'*32
        self.manager.add(self.a)
        self.manager.env = {}
        return route

    def configuration(self, route):
        route.config = Path(tempfile.mkdtemp(dir=self.root))
        (route.config/'client.conf.d').mkdir()
        file = route.config/'client.conf'
        file.write_text('fixture')
        return file

    def test_marker_failure_after_activation(self):
        route = self.live()
        before = route.name
        config = self.configuration(route)
        self.manager._send_app(self.manager.volume, self.a.service_token)
        self.manager.volume.send.assert_called_with(dict(add=self.a.service_token, pid=1245, sink=before))
        with mock.patch.object(os, 'replace', side_effect=OSError):
            self.manager.window(self.a, 301)
        self.manager.volume.send.assert_called_with(dict(route=self.a.service_token, sink=None))
        self.assertFalse(route.box.exists())  # no orphaned .active-* staging file
        self.assertEqual(config.read_text(), 'fixture')
        self.assertIs(self.manager.routes[self.a.app_id], route)
        due = self.manager.pending[self.a.app_id][2]
        self.manager.tick(due-.01)
        self.assertFalse(route.box.exists())
        self.manager.tick(due)
        self.assertEqual((route.box/'active').read_bytes(), b'301\n')
        self.assertEqual(route.name, before)
        self.manager.volume.send.assert_called_with(dict(route=self.a.service_token, sink=before))
        self.manager.remove(self.a)
        self.assertFalse(config.exists())

    def test_publish_failure_before_launch(self):
        with mock.patch.object(os, 'setxattr', side_effect=[None, OSError]):
            self.manager.window(self.a, 401)
        self.assertFalse((self.a.portal/'audio').exists())
        self.assertFalse(self.manager.routes)
        self.manager.playback.prepare = mock.Mock()
        self.manager.prepare(self.a, {})
        self.manager.playback.prepare.assert_called_once()

    def test_retries_are_bounded_and_explicit_reopen_recovers(self):
        route = self.live()
        with mock.patch.object(route, 'publish', side_effect=OSError) as publish:
            self.manager.window(self.a, 301)
            for _ in range(3):
                due = self.manager.pending[self.a.app_id][2]
                self.manager.tick(due)
            self.manager.tick(due+60)
            self.assertFalse(self.manager.pending)
            self.assertEqual(publish.call_count, 4)
            self.assertFalse(route.box.exists())
        self.manager.window(self.a, 301)
        self.assertEqual(route.reader, 301)
        self.assertTrue(route.box.exists())

    def test_retry_cancelled_on_replacement_and_exit(self):
        route = self.live()
        with mock.patch.object(route, 'publish', side_effect=OSError):
            self.manager.window(self.a, 301)
        due = self.manager.pending[self.a.app_id][2]
        self.manager.window(self.a, 302)
        self.manager.tick(due+1)
        self.assertEqual(route.reader, 302)
        with mock.patch.object(route, 'publish', side_effect=OSError):
            self.manager.window(self.a, 303)
        self.manager.remove(self.a)
        self.manager.tick(due+2)
        self.assertFalse(self.manager.pending)
        self.assertFalse(route.box.exists())

    def test_transient_shared_marker_loss(self):
        route = self.live()
        private = self.configuration(route)
        shared = self.configuration(self.manager.playback)
        fifo = (route.box/'playback').stat()
        self.manager.write = lambda path,data: path.write_bytes(data)
        self.manager.sync({self.a.service_token})
        worker = self.manager.volume
        worker.retry = 0
        worker.close.side_effect = lambda: setattr(worker, 'process', None)
        self.manager.workers = (worker,)
        marker = self.manager.box/'active'
        marker.unlink()
        with mock.patch.object(route,'_tick') as poll:
            self.manager.tick(10)
            self.manager.tick(10.1)
            worker.close.assert_called_once()
            worker.start.assert_not_called()
            poll.assert_not_called()
            self.assertTrue(self.manager.resident(self.a))
            self.assertTrue(private.exists() and shared.exists())
            marker.touch(mode=0o600)
            self.manager.tick(10.5)
            poll.assert_called_once()
            worker.start.assert_called_once()
            worker.send.assert_called_with(dict(add=self.a.service_token, pid=1245, sink=route.name))
        self.assertFalse(self.manager.suspended)
        self.assertTrue(self.manager.resident(self.a))
        self.assertTrue(os.path.samestat(fifo, (route.box/'playback').stat()))
        self.manager.close()
        self.assertFalse(route.box.exists() or private.exists() or shared.exists())

    def test_private_tick_does_not_copy_or_override_shared_output(self):
        route = self.attach(self.a, 300)
        class Host(dict):
            def copy(self):
                raise AssertionError('unnecessary full environment copy')
        host = Host(TUX_PLAYBACK_SINK=self.manager.playback.name)
        route.tick(host)
        route.tick(host)
        self.assertEqual(host['TUX_PLAYBACK_SINK'], self.manager.playback.name)

    def test_explicit_settings_preserved(self):
        route = self.attach(self.a, 300)
        route.proc = mock.Mock()
        route.ok = True
        env = dict(PULSE_SINK='chosen-output', PULSE_SOURCE='chosen-input',
                   PIPEWIRE_CONFIG_NAME='user.conf')
        with mock.patch.object(route, '_tick'):
            self.manager.prepare(self.a, env)
        self.assertEqual(env['PULSE_SINK'], 'chosen-output')
        self.assertEqual(env['PULSE_SOURCE'], 'chosen-input')
        self.assertEqual(env['PIPEWIRE_CONFIG_NAME'], 'user.conf')
        self.assertFalse(self.manager.routes)

    def test_existing_directory_rejected(self):
        outside = self.root/'unrelated'
        outside.mkdir()
        target = outside/'active'
        target.write_bytes(b'unrelated')
        (self.a.portal/'audio').symlink_to(outside)
        self.manager.window(self.a, 404)
        self.assertFalse(self.manager.routes)
        self.assertEqual(target.read_bytes(), b'unrelated')

    def test_no_reader(self):
        self.a.meta['_session'] = True
        self.manager.window(self.a, 220)
        self.manager.window(self.b, None)
        os.environ['TUX_WINDOW_AUDIO'] = '0'
        self.manager.window(self.b, 222)
        self.assertFalse(self.manager.routes)


if __name__ == '__main__':
    unittest.main()
