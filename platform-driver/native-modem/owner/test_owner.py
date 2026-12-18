#!/usr/bin/env python3
"""Host test with made-up data only: frames, the overlay, path escapes and what may reach the log."""
import importlib.machinery
import importlib.util
import os
import pathlib
import stat
import struct
import sys
import tempfile
import unittest

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('owner', str(here / 'titan2-modem-owner'))
spec = importlib.util.spec_from_loader('owner', loader)
owner = importlib.util.module_from_spec(spec)
loader.exec_module(owner)

SECRET = b'MADE-UP-SECRET-1234'


def wide(text):
    return text.encode('utf-16-le') + b'\0\0'


def request(op, blocks, slot=0, first=0):
    stream = owner.build_stream(blocks)
    return struct.pack('<4I', first, 20 + len(stream), owner.CCCI_FS_RX, slot) + struct.pack('<I', op) + stream


class Case(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        base = pathlib.Path(self.dir.name)
        self.low = base / 'low'
        (self.low / 'NVRAM' / 'NVD_IMEI').mkdir(parents=True)
        (self.low / 'NVRAM' / 'NVD_DATA').mkdir(parents=True)
        (self.low / 'NVRAM' / 'NVD_IMEI' / 'LD0B_001').write_bytes(SECRET)
        (self.low / 'NVRAM' / 'NVD_DATA' / 'AAAA_001').write_bytes(b'low data')
        (self.low / 'NVRAM' / 'NVD_DATA' / 'BBBB_001').write_bytes(b'x' * 10000)
        self.over = base / 'overlay'
        self.over.mkdir()
        self.store = owner.Store({'Z': str(self.low), 'Q': None}, str(self.over))
        self.fs = owner.FileService(self.store)

    def tearDown(self):
        self.dir.cleanup()

    def snapshot(self):
        return {p: p.read_bytes() for p in self.low.rglob('*') if p.is_file()}

    def open(self, path, flags=0):
        reply, _ = self.fs.op_open([wide(path), owner.pu(flags)])
        return struct.unpack('<i', reply[0])[0]

    def test_packet_layout_matches_the_vendor_header(self):
        frame = request(0x1001, [wide('Z:\\a'), owner.pu(5)], slot=3)
        self.assertEqual(struct.unpack_from('<I', frame, 4)[0], len(frame))
        op, blocks = owner.parse_blocks(frame)
        self.assertEqual(op, 0x1001)
        self.assertEqual(owner.wide_to_path(blocks[0]), 'Z:/a')
        self.assertEqual(struct.unpack('<I', blocks[1])[0], 5)
        reply = owner.build_packets(frame, op, [owner.pi(7)], owner.CCCI_FS_TX)
        self.assertEqual(len(reply), 1)
        first, length, channel, slot, field = struct.unpack_from('<5I', reply[0])
        self.assertEqual((first, length, channel & 0xffff, slot, field), (0, len(reply[0]), 15, 3, 0xffff1001))

    def test_long_reply_is_cut_and_marked(self):
        frame = request(0x1003, [owner.pi(1), owner.pu(9000)])
        packets = owner.build_packets(frame, 0x1003, [owner.pi(0), owner.pu(9000), b'y' * 9000], owner.CCCI_FS_TX)
        self.assertGreater(len(packets), 2)
        for i, packet in enumerate(packets):
            first = struct.unpack_from('<I', packet)[0]
            self.assertLessEqual(len(packet), owner.PACKET_LIMIT)
            self.assertEqual(bool(first & owner.FRAGMENT), i < len(packets) - 1)
            self.assertEqual(struct.unpack_from('<I', packet, 16)[0], 0xffff1003)
        stream = b''.join(p[20:] for p in packets)
        self.assertEqual(struct.unpack_from('<I', stream)[0], 3)

    def test_long_request_is_joined(self):
        whole = request(0x1004, [owner.pi(1), b'z' * 5000, owner.pu(5000)], slot=2)
        stream = whole[20:]
        cut = owner.CCCI_MTU
        head = struct.pack('<4I', owner.FRAGMENT, 20 + cut, owner.CCCI_FS_RX, 2) + whole[16:20] + stream[:cut]
        tail = struct.pack('<4I', 0, 20 + len(stream) - cut, owner.CCCI_FS_RX | (9 << 16), 2) + whole[16:20] + stream[cut:]
        join = owner.Reassembly()
        self.assertIsNone(join.feed(head))
        frame = join.feed(tail)
        op, blocks = owner.parse_blocks(frame)
        self.assertEqual((op, blocks[1]), (0x1004, b'z' * 5000))
        self.assertEqual(struct.unpack_from('<I', frame, 8)[0] >> 16, 9)

    def test_escape_is_refused(self):
        for path in ('Z:\\..\\..\\etc\\passwd', 'Z:\\NVRAM\\..\\..\\x', 'A:\\x', 'nothing'):
            self.assertLess(self.open(path), 0, path)
        reply, _ = self.fs.op_open([wide('Z:\\..\\x'), owner.pu(owner.OPEN_CREATE)])
        self.assertEqual(struct.unpack('<i', reply[0])[0], owner.FS_ACCESS_DENIED)

    def test_every_write_stays_out_of_the_partition(self):
        before = self.snapshot()
        path = 'Z:\\NVRAM\\NVD_DATA\\AAAA_001'
        handle = self.open(path)
        self.assertGreater(handle, 0)
        reply, _ = self.fs.op_write([owner.pi(handle), b'NEW', owner.pu(3)])
        self.assertEqual(struct.unpack('<i', reply[0])[0], 0)
        self.fs.op_close([owner.pi(handle)])
        handle = self.open(path)
        reply, _ = self.fs.op_read([owner.pi(handle), owner.pu(100)])
        self.assertEqual(reply[2], b'NEW data')
        self.fs.op_close([owner.pi(handle)])
        for op, blocks in (
                (self.fs.op_delete, [wide('Z:\\NVRAM\\NVD_DATA\\BBBB_001')]),
                (self.fs.op_mkdir, [wide('Z:\\NVRAM\\NEW')]),
                (self.fs.op_rename, [wide(path), wide('Z:\\NVRAM\\NVD_DATA\\CCCC_001')]),
                (self.fs.op_xdelete, [wide('Z:\\NVRAM\\NVD_DATA'), owner.pu(0x04)]),
                (self.fs.op_rmdir, [wide('Z:\\NVRAM\\NVD_DATA')])):
            reply, _ = op(blocks)
            self.assertGreaterEqual(struct.unpack('<i', reply[0])[0], 0, op.__name__)
        self.fs.op_cmpt_write([wide('Z:\\NVRAM\\X_001'),
                               struct.pack('<12I', 0x35, 0, 0, owner.OPEN_CREATE, 0, 0, 0, 2, 0xffffffff, 0, 0, 0), b'ab'])
        self.assertEqual(self.snapshot(), before)

    def test_delete_hides_the_lower_file_and_create_brings_it_back(self):
        path = 'Z:\\NVRAM\\NVD_DATA\\AAAA_001'
        self.fs.op_delete([wide(path)])
        self.assertEqual(self.open(path), owner.FS_FILE_NOT_FOUND)
        handle = self.open(path, owner.OPEN_CREATE)
        self.assertGreater(handle, 0)
        reply, _ = self.fs.op_read([owner.pi(handle), owner.pu(100)])
        self.assertEqual(reply[2], b'')

    def test_create_needs_a_parent_like_on_a_real_disk(self):
        self.assertEqual(self.open('Z:\\missing\\file', owner.OPEN_CREATE), owner.FS_FILE_NOT_FOUND)

    def test_read_only_handle_refuses_writes(self):
        handle = self.open('Z:\\NVRAM\\NVD_DATA\\AAAA_001', owner.OPEN_READ_ONLY)
        reply, _ = self.fs.op_write([owner.pi(handle), b'x', owner.pu(1)])
        self.assertEqual(struct.unpack('<i', reply[0])[0], owner.FS_GENERAL_FAILURE)

    def test_a_write_through_one_handle_moves_the_others(self):
        path = 'Z:\\NVRAM\\NVD_DATA\\AAAA_001'
        reader, writer = self.open(path), self.open(path)
        self.fs.op_read([owner.pi(reader), owner.pu(4)])
        self.fs.op_seek([owner.pi(writer), owner.pi(4), owner.pu(0)])
        self.fs.op_write([owner.pi(writer), b'DATA', owner.pu(4)])
        reply, _ = self.fs.op_read([owner.pi(reader), owner.pu(10)])
        self.assertEqual(reply[2], b'DATA')

    def test_find_sees_the_union(self):
        self.fs.op_delete([wide('Z:\\NVRAM\\NVD_DATA\\BBBB_001')])
        handle = self.open('Z:\\NVRAM\\NVD_DATA\\DDDD_001', owner.OPEN_CREATE)
        self.fs.op_close([owner.pi(handle)])
        reply, _ = self.fs.op_find_first([wide('Z:\\NVRAM\\NVD_DATA\\*'), b'\0', b'\0', owner.pu(64)])
        names, found = [], struct.unpack('<i', reply[0])[0]
        self.assertGreater(found, 0)
        names.append(reply[2].decode('utf-16-le').rstrip('\0'))
        while True:
            reply, _ = self.fs.op_find_next([owner.pi(found), owner.pu(64)])
            if struct.unpack('<i', reply[0])[0] != 0:
                break
            names.append(reply[2].decode('utf-16-le').rstrip('\0'))
        self.assertEqual(names, ['AAAA_001', 'DDDD_001'])
        self.assertEqual(struct.unpack('<i', reply[0])[0], owner.FS_NO_MORE_FILES)

    def test_extended_read_keeps_a_file_open_and_reuses_it(self):
        path = wide('Z:\\NVRAM\\NVD_DATA\\AAAA_001')
        desc = struct.pack('<12I', 0x0f, 0, 0, 0x100, 0, 0, 0, 0, 3, 0, 0xffffffff, 0)
        reply, _ = self.fs.op_cmpt_read_ex([path, desc])
        self.assertEqual(len(reply), 5)
        self.assertEqual(struct.unpack('<Ii', reply[0]), (0x0f, 0))
        self.assertEqual(struct.unpack('<I', reply[1])[0], 8)
        self.assertEqual(reply[3], b'low')
        handle = struct.unpack('<i', reply[4])[0]
        self.assertGreater(handle, 0)
        desc = struct.pack('<12I', 0x18, 0, 0, 0, 0, 0, 0, 0, 5, 0, handle, 0)
        reply, _ = self.fs.op_cmpt_read_ex([path, desc])
        self.assertEqual(struct.unpack('<Ii', reply[0]), (0x18, 0))
        self.assertEqual(reply[3], b' data')
        self.assertNotIn(handle, self.fs.handles)
        desc = struct.pack('<12I', 0x18, 0, 0, 0, 0, 0, 0, 0, 5, 0, handle, 0)
        reply, _ = self.fs.op_cmpt_read_ex([path, desc])
        self.assertEqual(struct.unpack('<Ii', reply[0]), (0, owner.FS_INVALID_HANDLE))
        desc = struct.pack('<12I', 0x1d, 0, 0, 0x100, 0, 0, 0, 0, 5, 0, 0xffffffff, 0)
        reply, _ = self.fs.op_cmpt_read_ex([wide('Z:\\none'), desc])
        self.assertEqual(struct.unpack('<Ii', reply[0]), (0, owner.FS_FILE_NOT_FOUND))
        self.assertEqual(struct.unpack('<i', reply[4])[0], -1)
        self.assertEqual(self.fs.table()[0x1026][1], self.fs.op_cmpt_read_ex)

    def test_compact_write_keeps_the_stock_layout(self):
        before = self.snapshot()
        path = wide('Z:\\NVRAM\\NVD_DATA\\AAAA_001')
        desc = struct.pack('<12I', 0x25, 0, 0, 0, 2, 0, 0, 3, 0xffffffff, 0, 0, 0)
        reply, _ = self.fs.op_cmpt_write([path, desc, b'XYZ'])
        self.assertEqual(struct.unpack('<Ii', reply[0]), (0x25, 0))
        handle = struct.unpack('<i', reply[1])[0]
        self.assertGreater(handle, 0)
        self.assertEqual(struct.unpack('<I', reply[2])[0], 3)
        desc = struct.pack('<12I', 0x34, 0, 0, 0, 0, 0, 0, 1, handle, 0, 0, 0)
        reply, _ = self.fs.op_cmpt_write([path, desc, b'Q'])
        self.assertEqual(struct.unpack('<Ii', reply[0]), (0x34, 0))
        self.assertNotIn(handle, self.fs.handles)
        self.assertEqual(pathlib.Path(self.store.up('Z', 'NVRAM/NVD_DATA/AAAA_001')).read_bytes(), b'QoXYZata')
        self.assertEqual(self.snapshot(), before)
        desc = struct.pack('<12I', 0x35, 0, 0, 0, 0, 0, 0, 1, 0xffffffff, 0, 0, 0)
        reply, _ = self.fs.op_cmpt_write([wide('Z:\\missing'), desc, b'Q'])
        self.assertEqual(struct.unpack('<Ii', reply[0]), (0, owner.FS_FILE_NOT_FOUND))
        desc = struct.pack('<12I', 0x35, 0, 0, owner.OPEN_CREATE, 0, 0, 0, 1, 0xffffffff, 0, 0, 0)
        reply, _ = self.fs.op_cmpt_write([wide('Z:\\new'), desc, b'Q'])
        self.assertEqual(struct.unpack('<Ii', reply[0]), (0x35, 0))
        self.assertEqual(pathlib.Path(self.store.up('Z', 'new')).read_bytes(), b'Q')

    def test_a_directory_opens_only_read_only(self):
        self.assertGreater(self.open('Z:\\NVRAM', owner.OPEN_READ_ONLY), 0)
        self.assertEqual(self.open('Z:\\NVRAM', 0), owner.FS_GENERAL_FAILURE)

    def move(self, src, dst, flags):
        reply, _ = self.fs.op_move([wide(src), wide(dst), owner.pu(flags)])
        return struct.unpack('<i', reply[0])[0]

    def test_move_follows_stock(self):
        a, b, c = 'Z:\\NVRAM\\NVD_DATA\\AAAA_001', 'Z:\\NVRAM\\NVD_DATA\\BBBB_001', 'Z:\\NVRAM\\NVD_DATA\\NEW_001'
        read = lambda path: self.fs.op_cmpt_read([wide(path), struct.pack('<10I', 0x19, 0, 0, 0x100, 0, 0, 0, 0, 99, 0)])[0]
        self.assertEqual(self.move(a, a, 1), owner.FS_PARAM_ERROR)
        self.assertEqual(self.move(a, b, 0), owner.FS_PARAM_ERROR)
        self.assertEqual(self.move(a, b, 0x20001), owner.FS_PARAM_ERROR)
        self.assertEqual(self.move(a, c, 2), owner.FS_GENERAL_FAILURE)         # KILL with no target copies nothing
        self.assertEqual(struct.unpack('<Ii', read(c)[0])[1], owner.FS_FILE_NOT_FOUND)
        self.assertEqual(self.move(a, b, 1), 0)                                # COPY overwrites without asking
        self.assertEqual(read(b)[3], b'low data')
        self.assertEqual(self.move(a, c, 3), 0)                                # KILL never removes the source
        self.assertEqual(read(a)[3], b'low data')
        self.assertEqual(read(c)[3], b'low data')
        self.assertEqual(self.move(a, c, 0x10002), 0)                          # OVERWRITE alone deletes the target
        self.assertEqual(struct.unpack('<Ii', read(c)[0])[1], owner.FS_FILE_NOT_FOUND)
        self.assertEqual(self.move(a, 'Z:\\missing\\x', 1), owner.FS_FILE_NOT_FOUND)
        self.assertEqual(self.move('Z:\\none', c, 1), owner.FS_FILE_NOT_FOUND)

    def rename(self, src, dst):
        reply, _ = self.fs.op_rename([wide(src), wide(dst)])
        return struct.unpack('<i', reply[0])[0]

    def test_rename_follows_stock(self):
        a, b = 'Z:\\NVRAM\\NVD_DATA\\AAAA_001', 'Z:\\NVRAM\\NVD_DATA\\NEW_001'
        self.assertEqual(self.rename(a, a), 0)
        self.assertGreater(self.open(a), 0)
        self.assertEqual(self.rename('Z:\\none', b), owner.FS_FILE_NOT_FOUND)
        self.assertEqual(self.rename(a, 'Q:\\x'), owner.FS_GENERAL_FAILURE)
        self.assertEqual(self.rename(a, 'Z:\\NVRAM'), owner.FS_GENERAL_FAILURE)

    def test_a_handle_survives_a_rename(self):
        a, b = 'Z:\\NVRAM\\NVD_DATA\\AAAA_001', 'Z:\\NVRAM\\NVD_DATA\\NEW_001'
        handle = self.open(a)
        self.fs.op_seek([owner.pi(handle), owner.pi(0), owner.pu(2)])
        self.fs.op_write([owner.pi(handle), b'+', owner.pu(1)])
        self.assertEqual(self.rename(a, b), 0)
        self.fs.op_write([owner.pi(handle), b'!', owner.pu(1)])
        self.fs.op_close([owner.pi(handle)])
        self.assertEqual(pathlib.Path(self.store.up('Z', 'NVRAM/NVD_DATA/NEW_001')).read_bytes(), b'low data+!')
        self.assertEqual(self.open(a), owner.FS_FILE_NOT_FOUND)

    def test_a_folder_renames(self):
        self.assertEqual(self.rename('Z:\\NVRAM\\NVD_DATA', 'Z:\\NVRAM\\MOVED'), 0)
        self.assertGreater(self.open('Z:\\NVRAM\\MOVED\\AAAA_001'), 0)
        self.assertEqual(self.open('Z:\\NVRAM\\NVD_DATA\\AAAA_001'), owner.FS_FILE_NOT_FOUND)

    def xdelete(self, path, flags):
        reply, _ = self.fs.op_xdelete([wide(path), owner.pu(flags)])
        return struct.unpack('<i', reply[0])[0]

    def test_xdelete_follows_stock(self):
        self.assertEqual(self.xdelete('Z:\\NVRAM\\NVD_DATA\\AAAA_001', 4), owner.FS_PARAM_ERROR)
        self.assertEqual(self.xdelete('Z:\\none', 4), owner.FS_FILE_NOT_FOUND)
        self.assertEqual(self.xdelete('Z:\\NVRAM', 0x20), owner.FS_PARAM_ERROR)
        self.assertEqual(self.xdelete('Z:\\NVRAM', 0x08), owner.FS_GENERAL_FAILURE)  # rmdir of a folder with files
        self.assertEqual(self.xdelete('Z:\\NVRAM\\NVD_DATA', 0x04), 2)
        self.assertEqual(self.open('Z:\\NVRAM\\NVD_DATA\\AAAA_001'), owner.FS_FILE_NOT_FOUND)
        self.assertEqual(self.xdelete('Z:\\NVRAM', 0x1c), 4)

    def test_count_and_folder_size_tell_missing_from_not_a_folder(self):
        for op in (self.fs.op_count, self.fs.op_folder_size):
            self.assertEqual(struct.unpack('<i', op([wide('Z:\\none'), owner.pu(0x14)])[0][0])[0], owner.FS_FILE_NOT_FOUND)
            self.assertEqual(struct.unpack('<i', op([wide('Z:\\NVRAM\\NVD_DATA\\AAAA_001'), owner.pu(0x14)])[0][0])[0],
                             owner.FS_PARAM_ERROR)

    def test_folder_size_counts_like_stock(self):
        reply, _ = self.fs.op_folder_size([wide('Z:\\NVRAM\\NVD_DATA'), owner.pu(2)])
        # 8 bytes -> 1 cluster, 10000 bytes -> 3: stock adds size/cluster + 1 and nothing for a folder
        self.assertEqual(struct.unpack('<i', reply[0])[0], 1 + 3)

    def test_overlay_only_drives_exist_from_the_start(self):
        reply, _ = self.fs.op_attributes([wide('Q:\\')])
        self.assertEqual(struct.unpack('<i', reply[0])[0] & owner.ATTR_DIR, owner.ATTR_DIR)
        reply, _ = self.fs.op_mkdir([wide('Q:\\cacerts')])
        self.assertEqual(struct.unpack('<i', reply[0])[0], 0)

    def test_a_partition_going_away_is_a_failure_not_a_missing_file(self):
        before = dict(self.store.roots)
        self.store.roots['Z'] = str(self.low) + '-gone'
        self.assertEqual(self.open('Z:\\NVRAM\\NVD_DATA\\AAAA_001', owner.OPEN_CREATE), owner.FS_GENERAL_FAILURE)
        self.assertEqual(os.listdir(self.over).count('drive-Z'), 0)
        self.store.roots.update(before)

    def test_leftovers_of_a_crash_are_cleared(self):
        part = self.over / 'drive-Z' / 'NVRAM'
        part.mkdir(parents=True)
        (part / ('x' + owner.PARTIAL)).write_bytes(b'half')
        owner.Store({'Z': str(self.low)}, str(self.over))
        self.assertEqual(list(part.iterdir()), [])

    def test_restore_brings_back_the_partition_file(self):
        path = 'Z:\\NVRAM\\NVD_DATA\\AAAA_001'
        handle = self.open(path)
        self.fs.op_write([owner.pi(handle), b'BAD', owner.pu(3)])
        self.fs.op_close([owner.pi(handle)])
        reply, _ = self.fs.op_restore([wide(path)])
        self.assertEqual(struct.unpack('<i', reply[0])[0], 0)
        handle = self.open(path)
        self.assertEqual(self.fs.op_read([owner.pi(handle), owner.pu(99)])[0][2], b'low data')
        reply, _ = self.fs.op_restore([wide('Z:\\none')])
        self.assertEqual(struct.unpack('<i', reply[0])[0], owner.FS_GENERAL_FAILURE)

    def test_shutdown_closes_everything(self):
        self.open('Z:\\NVRAM\\NVD_DATA\\AAAA_001')
        self.assertEqual(self.fs.op_shutdown([])[0], [])
        self.assertEqual(self.fs.handles, {})

    def test_a_failed_fsync_still_closes(self):
        handle = self.open('Z:\\NVRAM\\NVD_DATA\\NEW', owner.OPEN_CREATE)
        fd = self.fs.handles[handle]['fd']
        real = owner.os.fsync
        def fail(_):
            raise OSError(5, 'no')
        owner.os.fsync = fail
        try:
            self.assertEqual(self.fs._close(handle), 0)
        finally:
            owner.os.fsync = real
        with self.assertRaises(OSError):
            os.fstat(fd)

    def test_an_empty_block_gets_a_refusal_without_running_the_op(self):
        frame = request(0x1004, [owner.pi(1), b'', owner.pu(0)])
        op, name, reply, _ = owner.answer_request(self.fs.table(), frame)
        self.assertEqual((op, name, reply), (0x1004, 'write', [owner.pi(owner.FS_PARAM_ERROR)]))

    def test_a_failing_operation_still_gets_an_answer(self):
        table = {0x1001: ('open', lambda b: 1 / 0)}
        op, name, reply, text = owner.answer_request(table, request(0x1001, [b'x']))
        self.assertEqual((name, reply), ('failed', [owner.pi(owner.FS_PARAM_ERROR)]))
        self.assertIn('ZeroDivisionError', text)

    def test_a_short_last_fragment_still_completes_the_request(self):
        whole = request(0x1001, [wide('Z:\\a'), owner.pu(5)], slot=1)
        stream = whole[20:]
        head = struct.pack('<4I', owner.FRAGMENT, 20 + len(stream) - 1, owner.CCCI_FS_RX, 1) + whole[16:20] + stream[:-1]
        tail = struct.pack('<4I', 0, 21, owner.CCCI_FS_RX, 1) + whole[16:20] + stream[-1:]
        join = owner.Reassembly()
        self.assertIsNone(join.feed(head))
        self.assertEqual(owner.parse_blocks(join.feed(tail))[0], 0x1001)

    def test_a_broken_log_does_not_raise(self):
        real = sys.stdout
        read_end, write_end = os.pipe()
        os.close(read_end)
        sys.stdout = os.fdopen(write_end, 'w')
        try:
            owner.log('nobody is reading this')
            owner.log('nor this')
        finally:
            broken, sys.stdout = sys.stdout, real
            try:
                broken.close()
            except OSError:
                pass

    def test_a_full_port_times_out_instead_of_spinning(self):
        read_end, write_end = os.pipe()
        os.set_blocking(write_end, True)
        while True:                       # fill the pipe
            os.set_blocking(write_end, False)
            try:
                os.write(write_end, bytes(65536))
            except BlockingIOError:
                break
        os.set_blocking(write_end, True)
        real = owner.time.sleep
        owner.time.sleep = lambda _: None
        try:
            with self.assertRaises(OSError):
                owner.write_all(write_end, bytes(65536))
        finally:
            owner.time.sleep = real
        self.assertTrue(os.get_blocking(write_end))
        os.close(read_end)
        os.close(write_end)

    def test_compact_read(self):
        desc = struct.pack('<10I', 0x1f, 0, 0, 0, 0, 2, 0, 0, 3, 0)
        reply, _ = self.fs.op_cmpt_read([wide('Z:\\NVRAM\\NVD_DATA\\AAAA_001'), desc])
        self.assertEqual(struct.unpack('<Ii', reply[0]), (0x1f, 0))
        self.assertEqual(struct.unpack('<I', reply[1])[0], 8)
        self.assertEqual(reply[3], b'w d')
        reply, _ = self.fs.op_cmpt_read([wide('Z:\\none'), desc])
        self.assertEqual(struct.unpack('<Ii', reply[0]), (0, owner.FS_FILE_NOT_FOUND))

    def test_nothing_read_or_written_reaches_a_log_text(self):
        identity = 'Z:\\NVRAM\\NVD_IMEI\\LD0B_001'
        handle = self.open(identity)
        for reply, text in (self.fs.op_read([owner.pi(handle), owner.pu(100)]),
                            self.fs.op_write([owner.pi(handle), SECRET, owner.pu(len(SECRET))]),
                            self.fs.op_cmpt_read([wide(identity), struct.pack('<10I', 0x1f, 0, 0, 0, 0, 0, 0, 0, 100, 0)]),
                            self.fs.op_attributes([wide(identity)]),
                            self.fs.op_detail([wide(identity)])):
            self.assertNotIn(SECRET.decode(), text)
            self.assertNotIn('LD0B', text)
            self.assertNotIn('IMEI', text)

    def test_overlay_files_are_private(self):
        handle = self.open('Z:\\NVRAM\\NVD_DATA\\AAAA_001')
        self.fs.op_write([owner.pi(handle), b'x', owner.pu(1)])
        path = self.store.up('Z', 'NVRAM/NVD_DATA/AAAA_001')
        self.assertEqual(stat.S_IMODE(os.stat(path).st_mode) & 0o077, 0)

    def test_a_property_reply(self):
        frame = struct.pack('<4I', 0, 0, owner.CCCI_RPC_RX, 1) + struct.pack('<I', 0x400f) + owner.build_stream([b'ro.a\0'])
        op, reply, _ = owner.rpc_reply(frame, {'ro.a': 'yes'}, None)
        self.assertEqual((op, reply[0], reply[1]), (0x400f, owner.pi(3), b'yes\0'))
        op, reply, text = owner.rpc_reply(frame, {}, None)
        self.assertEqual((reply[0], reply[1]), (owner.pi(0), b'\0'))
        self.assertNotIn('ro.a', text)

    def partition(self, drdi):
        """A made-up modem partition: one section before the RF tables, and a cert after them."""
        def section(name, data, last=0):
            head = bytearray(0x200)
            struct.pack_into('<II', head, 0, owner.IMAGE_MAGIC, len(data))
            head[8:8 + len(name)] = name
            struct.pack_into('<I', head, 0x34, 0x200)
            struct.pack_into('<I', head, 0x40, last)
            struct.pack_into('<I', head, 0x44, 0x10)
            return bytes(head) + data + bytes(-len(data) & 0xf)
        path = pathlib.Path(self.dir.name) / 'modem'
        path.write_bytes(section(b'md1rom', b'r' * 0x35) + section(b'md1drdi', drdi) + section(b'cert1', b'c', 1))
        return str(path)

    def test_image_lookup_matches_the_stock_walk(self):
        path = self.partition(b'D' * 0x100)
        self.assertEqual(owner.find_image(path, 'md1drdi'), (0x200 + 0x40 + 0x200, 0x100))
        with self.assertRaises(OSError):
            owner.find_image(path, 'nothing')

    def test_rf_tables(self):
        drdi = bytes(range(256)) * 8
        path = self.partition(drdi)
        shared = bytearray(owner.RF_SHARED_SIZE)
        tables = owner.RfTables(path, shared, owner.find_image(path, 'md1drdi'))
        init = bytearray(0xbc)
        init[:6] = bytes([1, 7, 0, 0, 3, 2])
        struct.pack_into('<IIII', init, 8, 0, 16, 32, 8)
        frame = struct.pack('<4I', 0, 0, owner.CCCI_RPC_RX, 1) + struct.pack('<I', 0x4014) + owner.build_stream([bytes(init)])
        _, reply, _ = owner.rpc_reply(frame, {}, tables)
        self.assertEqual((reply[0], reply[1]), (owner.pi(0), bytes([0, 7, 0, 0, 3, 0, 0, 0])))
        copy = bytearray(0xbc)
        copy[:5] = bytes([2, 8, 0, 0, 1])
        struct.pack_into('<III', copy, 8, 3, 0x101, 16)
        struct.pack_into('<III', copy, 20, 32, 0x200, 8)
        frame = struct.pack('<4I', 0, 0, owner.CCCI_RPC_RX, 1) + struct.pack('<I', 0x4014) + owner.build_stream([bytes(copy)])
        _, reply, text = owner.rpc_reply(frame, {}, tables)
        self.assertEqual((reply[0], reply[1]), (owner.pi(0), bytes([0, 8, 0, 0, 0, 0, 0, 0])))
        self.assertEqual(bytes(shared[0x101:0x111]), drdi[3:19])
        self.assertEqual(bytes(shared[0x200:0x208]), drdi[32:40])
        self.assertEqual(shared[0x100], 0)
        self.assertEqual(shared[0x111], 0)
        self.assertIn('24 bytes', text)
        _, reply, text = owner.rpc_reply(frame, {}, tables)
        self.assertIn('already', text)
        self.assertEqual(reply[0], owner.pi(0))

    def test_rf_tables_refuse_out_of_bounds(self):
        path = self.partition(b'D' * 64)
        shared = bytearray(owner.RF_SHARED_SIZE)
        tables = owner.RfTables(path, shared, owner.find_image(path, 'md1drdi'))
        init = bytearray(0xbc)
        init[:6] = bytes([1, 1, 0, 0, 3, 1])
        struct.pack_into('<II', init, 8, 60, 16)
        result, reply, _ = tables.handle(bytes(init))
        self.assertEqual((result, reply[0], reply[6]), (-1, 0xfe, 0xff))
        struct.pack_into('<II', init, 8, 0, 16)
        self.assertEqual(tables.handle(bytes(init))[0], 0)
        copy = bytearray(0xbc)
        copy[:5] = bytes([2, 1, 0, 0, 1])
        struct.pack_into('<III', copy, 8, 0, owner.RF_SHARED_SIZE - 4, 8)
        result, reply, _ = tables.handle(bytes(copy))
        self.assertEqual((result, reply[0]), (-1, 0xff))
        self.assertEqual(bytes(shared), bytes(owner.RF_SHARED_SIZE))

    def test_the_running_build_picks_the_slot(self):
        base = pathlib.Path(self.dir.name)
        (base / 'm_a').write_bytes(b'x' * 100 + b'MOLY.TEST.V51\0')
        (base / 'm_b').write_bytes(b'x' * 100 + b'MOLY.TEST.V27\0')
        self.assertEqual(owner.running_modem_partition('MOLY.TEST.V27', prefix=str(base / 'm_')), str(base / 'm_b'))
        with self.assertRaises(OSError):
            owner.running_modem_partition('MOLY.TEST.V99', prefix=str(base / 'm_'))
        # Two slots with the running build are accepted only when they are the same bytes.
        (base / 'n_a').write_bytes(b'x' * 64 + b'MOLY.TEST.V27' + b'y' * 64)
        (base / 'n_b').write_bytes(b'x' * 64 + b'MOLY.TEST.V27' + b'y' * 64)
        self.assertEqual(owner.running_modem_partition('MOLY.TEST.V27', prefix=str(base / 'n_')), str(base / 'n_a'))
        (base / 'n_b').write_bytes(b'x' * 64 + b'MOLY.TEST.V27' + b'z' * 64)
        with self.assertRaises(OSError):
            owner.running_modem_partition('MOLY.TEST.V27', prefix=str(base / 'n_'))
        (base / 'n_b').write_bytes(b'x' * 64 + b'MOLY.TEST.V27' + b'y' * 65)
        with self.assertRaises(OSError):
            owner.running_modem_partition('MOLY.TEST.V27', prefix=str(base / 'n_'))

    def test_trim_save_writes_nothing_and_unknown_gets_the_stock_answer(self):
        frame = struct.pack('<4I', 0, 0, owner.CCCI_RPC_RX, 1) + struct.pack('<I', 0x4015) + owner.build_stream([bytes(8)])
        self.assertEqual(owner.rpc_reply(frame, {}, None)[1], [owner.pi(0), owner.pi(0)])
        frame = struct.pack('<4I', 0, 0, owner.CCCI_RPC_RX, 1) + struct.pack('<I', 0x4999) + owner.build_stream([])
        self.assertEqual(owner.rpc_reply(frame, {}, None)[1], [owner.pi(-2)])

    def test_radio_on_drops_to_cfun4_before_switching_sim_slot(self):
        import unittest.mock
        sent = []
        state = {'cfun': 0, 'slot': 2, 'sim_slot': 1}

        def fake_at(_fd, cmd, wait=30):
            sent.append(cmd)
            if cmd == 'AT+CFUN=4':
                state['cfun'] = 4
                return [b'OK']
            if cmd == 'AT+CFUN=1':
                state['cfun'] = 1
                return [b'OK']
            if cmd == 'AT+ESIMMAP?':
                return [f"+ESIMMAP: {state['slot']}".encode(), b'OK']
            if cmd.startswith('AT+ESIMMAP='):
                if state['cfun'] != 4:
                    return [b'+CME ERROR: 100']
                state['slot'] = int(cmd.split('=')[1])
                return [b'OK']
            if cmd == 'AT+CPIN?':
                if state['slot'] == state['sim_slot']:
                    return [b'+CPIN: READY', b'OK']
                return [b'+CME ERROR: 10']
            return [b'OK']

        lock_path = str(pathlib.Path(self.dir.name) / 'at.lock')
        tty_path = str(pathlib.Path(self.dir.name) / 'ttyC0')
        pathlib.Path(tty_path).write_bytes(b'')
        real_open = os.open

        def fake_open(path, flags, mode=0o777):
            if path == '/dev/ttyC0':
                return real_open(tty_path, flags, mode)
            return real_open(path, flags, mode)

        with unittest.mock.patch.object(owner, 'AT_LOCK', lock_path), \
                unittest.mock.patch.object(owner, 'at_command', side_effect=fake_at), \
                unittest.mock.patch.object(owner.time, 'sleep'), \
                unittest.mock.patch.object(owner.os, 'open', side_effect=fake_open):
            owner.radio_on()

        self.assertEqual(state['slot'], 1)
        self.assertEqual(state['cfun'], 1)
        # Must drop to CFUN=4 before ESIMMAP=1 and restore CFUN=1 after
        idx_map = sent.index('AT+ESIMMAP=1')
        self.assertEqual(sent[idx_map - 1], 'AT+CFUN=4')
        self.assertEqual(sent[idx_map + 1], 'AT+CFUN=1')

        # Second call with slot already on SIM must NOT drop to CFUN=4 or switch ESIMMAP
        sent.clear()
        with unittest.mock.patch.object(owner, 'AT_LOCK', lock_path), \
                unittest.mock.patch.object(owner, 'at_command', side_effect=fake_at), \
                unittest.mock.patch.object(owner.time, 'sleep'), \
                unittest.mock.patch.object(owner.os, 'open', side_effect=fake_open):
            owner.radio_on()
        self.assertNotIn('AT+CFUN=4', sent)
        self.assertFalse(any(c.startswith('AT+ESIMMAP=') for c in sent))


if __name__ == '__main__':
    unittest.main()
