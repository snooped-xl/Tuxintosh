# SPDX-License-Identifier: GPL-3.0-or-later
"""Synthetic PSI samples. Does not read the user's catalog or system pressures."""
from pathlib import Path
import runpy
import unittest
import io
import sqlite3
import threading
from unittest.mock import Mock, patch

index = runpy.run_path(str(Path(__file__).resolve().parents[1]/"index/linux-search.py"))
Pressure = index["ScanPressure"]


class IndexPressure(unittest.TestCase):
    def setUp(self):
        # Never sample the runner's desktop scope. CPU scenarios inject
        # their own file or counter, and discovery calls the static method.
        self.enterContext(patch.dict('os.environ',{'TUX_INDEX_CPU':'0'}))

    def test_cpu_uses_only_desktop_scope(self):
        scope='user.slice/app.slice/tuxintosh-desktop-123-0123456789.scope'
        for path,expected in [(scope,Path('/sys/fs/cgroup')/scope/'cpu.pressure'),
                              ('other.scope',None),('tuxintosh-desktop-123-abc.scope',None),
                              ('../'+scope,None),('/'+scope,None),(scope+'/child.scope',None)]:
            with patch('builtins.open',return_value=io.BytesIO(('0::/'+path+'\n').encode())):
                self.assertEqual(Pressure.desktop_cpu(),expected)
        with patch('builtins.open',side_effect=FileNotFoundError):
            self.assertIsNone(Pressure.desktop_cpu())
        with patch.dict('os.environ',{'TUX_INDEX_CPU':'0'}), patch.object(Pressure,'desktop_cpu') as scope_reader:
            self.assertIsNone(Pressure().cpu)
            scope_reader.assert_not_called()

    def test_local_reclaim_requires_stalls_and_two_samples(self):
        p=Pressure()
        p.totals=Mock(side_effect=[(0,x) for x in (0,0,3000,6000,9000,12000,15000,18000)])
        p.memory=Mock()
        p.memory.open.side_effect=[io.BytesIO(b'pgsteal_kswapd 0\npgsteal '+str(v).encode()+b'\n')
            for v in (0,4000,8000,12000,0,4096,8192)]+[FileNotFoundError()]
        for i,active in enumerate((False,False,False,True,False,False,True,False)):
            now=i*.25
            pause=p.delay(now-.004,now)
            self.assertEqual(p.rendering,active)
            if active:self.assertAlmostEqual(pause,.044)
        self.assertIsNone(p.memory)

    def test_cpu_full_and_recovery(self):
        p=Pressure()
        p.totals=Mock(return_value=(0,0))
        p.cpu=Mock()
        p.cpu.open.side_effect=[io.BytesIO(b'some avg10=25 total=100000\nfull avg10=0 total='+str(x).encode()+b'\n')
                                for x in (0,7500,15000,35000,35000,35000,1)]
        for t,expected in ((0,0),(.25,0),(.5,.02),(.75,.06),(1,.02),(1.25,0),(1.5,0)):
            self.assertAlmostEqual(p.delay(t-.02,t),expected)
        self.assertEqual(p.cpu.open.call_count,7)
        self.assertFalse(p.slow or p.severe)

    def test_cpu_thresholds_and_sampling_budget(self):
        p=Pressure()
        p.totals=Mock(return_value=(0,0))
        p.cpu_wait=Mock(side_effect=[0,4999,9999,14999,24999,1,1])
        for t,expected in ((0,0),(.25,0),(.5,0),(.75,.008),(1,.024),
                           (1.25,.008),(1.5,0)):
            self.assertAlmostEqual(p.delay(t-.008,t),expected)
            # Many small batches should not trigger a PSI read per batch.
            self.assertAlmostEqual(p.delay(t,t+.008),expected)
        self.assertEqual(p.cpu_wait.call_count,7)
        self.assertEqual(p.totals.call_count,7)

    def test_cpu_missing_or_bad_preserves_io_policy(self):
        for v in (PermissionError(),io.BytesIO(b'some total=12345678\n'),io.BytesIO(b'full total=bad\n')):
            p=Pressure()
            p.cpu=Mock()
            p.cpu.open.side_effect=[v]
            p.totals=Mock(side_effect=[(0,0),(0,60000)])
            self.assertEqual(p.delay(0,0),0)
            self.assertIsNone(p.cpu)
            self.assertAlmostEqual(p.delay(.23,.25),.06)

    def test_sustained_cpu_contention_and_recovery(self):
        p=Pressure()
        p.totals=Mock(return_value=(0,0))
        p.cpu_wait=Mock(side_effect=[0,12500,23000,32000,38000,38000,None])
        for t,expected in ((0,0),(.25,.012),(.5,.044),(.75,.044),
                           (1,.044),(1.25,.004),(1.5,0)):
            self.assertAlmostEqual(p.delay(t-.004,t),expected)
        self.assertEqual(p.render,0)

    def test_oscillating_encode_pressure(self):
        p=Pressure()
        p.totals=Mock(return_value=(0,0))
        counter=0
        # A high sample by itself never triggers. Interleaved high and
        # moderate samples do. The extra delay must still unwind promptly.
        for i,(amount,active) in enumerate(((0,False),(9000,False),(6000,False),
                (9000,True),(9000,True),(9000,True),(6000,True),(6000,True),
                (6000,True),(6000,False),(0,False),(9000,False),(9000,True),(0,False))):
            counter+=amount
            p.cpu_wait=Mock(return_value=counter)
            now=i*.25
            pause=p.delay(now-.004,now)
            self.assertEqual(p.rendering,active)
            if active:self.assertAlmostEqual(pause,.044)

    def test_busy_notifications_do_not_rearm_the_scanner(self):
        writer=index["Writer"](Mock(home='/home/demo'),None,threading.Event(),Mock(),600)
        writer.watch.outside=None
        now=[0.0]
        def wake(delay):
            now[0]+=min(delay,.003)
            return {'/home/demo'}
        writer.watch.read=wake
        writer.directory=Mock()
        writer.documents=Mock()
        with patch('time.monotonic',side_effect=lambda:now[0]):
            writer.rest(.090)
        self.assertAlmostEqual(now[0],.09)
        self.assertGreaterEqual(writer.directory.call_count,3)
        self.assertEqual(writer.documents.call_count,writer.directory.call_count)

    def test_idle_trigger_hysteresis_and_recovery(self):
        for mem, io in ((6000, 0), (0, 14000)):
            p = Pressure()
            p.totals = Mock(side_effect=[(0,0), (mem,io), (mem*2,io*2)] + [(mem*2,io*2)]*2)
            self.assertEqual(p.delay(0,0), 0)
            self.assertEqual(p.delay(.22,.25), 0)
            self.assertAlmostEqual(p.delay(.47,.5), .03)
            self.assertAlmostEqual(p.delay(.48,.6), .048)
            self.assertEqual(p.totals.call_count, 3)
            self.assertGreater(p.delay(.72,.75), 0)
            self.assertEqual(p.delay(.97,1), 0)
            self.assertFalse(p.slow)

    def test_severe_pressure_is_bounded_and_recovers(self):
        for mem,io in ((30000,0),(0,60000)):
            p=Pressure()
            p.totals=Mock(side_effect=[(0,0),(mem,io),(mem,io),(mem,io),FileNotFoundError()])
            self.assertEqual(p.delay(0,0),0)
            self.assertAlmostEqual(p.delay(.23,.25),.06)
            self.assertAlmostEqual(p.delay(.18,.30),.096)
            self.assertAlmostEqual(p.delay(.48,.50),.02)
            self.assertEqual(p.delay(.73,.75),0)
            self.assertEqual(p.delay(.98,1),0)
            self.assertFalse(p.severe or p.slow)

    def test_missing_stale_and_reset(self):
        for sample, t in ((FileNotFoundError(), .5), ((0,0), .5), ((999999,0), 3)):
            p = Pressure()
            p.totals = Mock(side_effect=[(0,0), (30000,0), sample])
            p.delay(0,0)
            self.assertGreater(p.delay(.2,.25), 0)
            self.assertEqual(p.delay(t-.04,t), 0)
            self.assertFalse(p.slow)


class EmptyTextQueue(unittest.TestCase):
    def test_idle_avoids_sql_reads_and_rearms_after_insert_or_restart(self):
        tree=Mock(home='/home/demo')
        tree.data.return_value=b'change'
        db=sqlite3.connect(':memory:')
        self.addCleanup(db.close)
        db.executescript(index['SCHEMA'])
        def writer():
            w=index['Writer'](tree,None,threading.Event(),None,600)
            w.db=db
            w.text_pages=1024
            return w
        w=writer()
        self.assertFalse(w.documents())
        log=[]
        db.set_trace_callback(log.append)
        for _ in range(40):
            self.assertFalse(w.documents())
        self.assertEqual(log,[])
        def row(n):
            return (f'/home/demo/{n}.txt','/home/demo',f'{n}.txt','txt',6,1,1,str(n),1)
        w.insert([row(1)])
        self.assertTrue(w.documents())
        self.assertFalse(w.documents())
        w.fresh.append(row(2))
        w.flush()
        self.assertTrue(writer().documents())
        self.assertEqual(tree.data.call_count,2)
        self.assertEqual(db.execute('SELECT count(*) FROM entry WHERE content=2').fetchone()[0],2)

    def test_capacity_pause_is_not_an_empty_queue(self):
        db=sqlite3.connect(':memory:')
        self.addCleanup(db.close)
        db.executescript(index['SCHEMA'])
        tree=Mock(home='/home/demo')
        tree.data.return_value=b'change'
        w=index['Writer'](tree,None,threading.Event(),None,600)
        w.db=db
        w.text_pages=1
        w.insert([('/home/demo/x.txt','/home/demo','x.txt','txt',6,1,1,'4',1)])
        self.assertFalse(w.documents())
        self.assertGreater(w.retry_text,0)
        w.text_pages=1024
        w.retry_text=0
        self.assertTrue(w.documents())
        self.assertEqual(tree.data.call_count,1)


if __name__ == "__main__":
    unittest.main()
