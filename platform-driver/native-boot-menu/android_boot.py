"""One reviewed Android kexec path for the R90 boot menu; no partition writes."""
import ctypes
import hashlib
import os
import subprocess
import uuid

SYS_KEXEC_FILE_LOAD = 294
SYS_REBOOT_ARM64 = 142
MAGIC1 = 0xFEE1DEAD
MAGIC2 = 0x28121969
REBOOT_KEXEC = 0x45584543
KEXEC_FILE_NO_CMA = 0x10
CMDLINE = b' console=tty0 root=/dev/ram nosoftlockup 8250.nr_uarts=3 vmalloc=400M swiotlb=noforce transparent_hugepage=never cgroup.memory=nosocket,nokmem disable_dma32=on firmware_class.path=/vendor/firmware gpt=1 loop.max_part=7 ufshcd_core.poll_queues=0 mem_info=[UFS]_version:3.10+vendor_id:0x12c+ufs_id:MT512GBCAV8U31+ufs_fwver:0104+Micron+MT30AZZZDDB0TPWL-031+49152+49152 panel-A61QWERTY46.__enable=1 earlycon=uart8250,mmio32,0x11001000 console=ttyS0,921600n1 log_buf_len=4M mtk_printk_ctrl.disable_uart=0 usb2jtag_mode=0 root=/dev/ram bootopt=64S3,32N2,64N2 ramoops.mem_address=0x48090000 ramoops.mem_size=0xe0000 ramoops.pmsg_size=0x80000 ramoops.console_size=0x40000 bootconfig androidboot.slot_suffix=_b\0'
BOOT_IMAGE = '/dev/sdc64'
VENDOR_BOOT = '/dev/sdc65'
INIT_BOOT = '/dev/sdc66'
IMAGE_SIZE = 16498955
RAMDISK_SIZE = 25275401
INIT_SIZE = 2158132
IMAGE_SHA256 = '3d435e01db1063d7d7ab60a25a06dc2a60b97512f3d582d751e79b2c06b7f873'
RAMDISK_SHA256 = 'cd145c60212edf34d573dd598b0e78a6990735f25b291024f5fe8920dd9ded26'
INIT_SHA256 = 'a07b615e86f8ec2f019718255d772883c15355b952a36e34d5e4228b49a1ed5d'
COMPOSED_SHA256 = '53010f73b2fcefbc0ac16526f29d125f5a05036fd7ecd1bec26d908fcfd92ca1'
BOOTCONFIG_TEXT = (b'androidboot.vbmeta.device_state = unlocked\n'
                   b'androidboot.verifiedbootstate = orange\n'
                   b'androidboot.slot_suffix = _b\n'
                   b'androidboot.hardware = mt6878\n')
BOOTCONFIG_TRAILER = (len(BOOTCONFIG_TEXT).to_bytes(4, 'little') +
                      sum(BOOTCONFIG_TEXT).to_bytes(4, 'little') + b'#BOOTCONFIG\n')


def _verified_bytes(path, expected_sha256, maximum):
    try:
        info = os.lstat(path)
    except OSError as error:
        raise ValueError(f'invalid Android payload: {path}') from error
    if not os.path.isfile(path) or os.path.islink(path) or info.st_size == 0 or info.st_size > maximum:
        raise ValueError(f'invalid Android payload: {path}')
    raw = open(path, 'rb').read()
    if hashlib.sha256(raw).hexdigest() != expected_sha256:
        raise ValueError(f'Android payload hash differs: {path}')
    return raw


def _decode(source, expected_sha256, size, label):
    output = f'/var/tmp/titan2-android-{label}-{uuid.uuid4().hex}'
    subprocess.run(['/r89/lz4dec', source, output, '4096', str(size)], check=True)
    try:
        raw = _verified_bytes(output, expected_sha256, 128 * 1024**2)
        if label == 'image' and raw[56:60] != b'ARM\x64':
            raise ValueError('not an ARM64 Linux Image')
        fd = os.open(output, os.O_RDONLY | os.O_CLOEXEC)
    finally:
        os.unlink(output)
    return fd


def _compose(generic_fd, vendor_fd):
    output = f'/var/tmp/titan2-android-composed-{uuid.uuid4().hex}'
    with os.fdopen(os.open(output, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o600), 'wb') as out:
        for fd in (vendor_fd, generic_fd):
            os.lseek(fd, 0, os.SEEK_SET)
            while True:
                chunk = os.read(fd, 1024 * 1024)
                if not chunk:
                    break
                out.write(chunk)
        out.write(BOOTCONFIG_TEXT)
        out.write(BOOTCONFIG_TRAILER)
    try:
        _verified_bytes(output, COMPOSED_SHA256, 128 * 1024**2)
        fd = os.open(output, os.O_RDONLY | os.O_CLOEXEC)
    finally:
        os.unlink(output)
    return fd


def enter_android(libc=None, image=BOOT_IMAGE, ramdisk=VENDOR_BOOT, init_boot=INIT_BOOT):
    """Load the reviewed Android image once, then enter it with REBOOT_KEXEC.

    Any error propagates to the caller. There is no retry, native fallback or partition operation.
    """
    if libc is None:
        libc = ctypes.CDLL(None, use_errno=True)
    kernel_fd = _decode(image, IMAGE_SHA256, IMAGE_SIZE, 'image')
    try:
        generic_fd = _decode(init_boot, INIT_SHA256, INIT_SIZE, 'generic')
        try:
            vendor_fd = _decode(ramdisk, RAMDISK_SHA256, RAMDISK_SIZE, 'vendor')
            try:
                initrd_fd = _compose(generic_fd, vendor_fd)
            finally:
                os.close(vendor_fd)
        finally:
            os.close(generic_fd)
    except BaseException:
        os.close(kernel_fd)
        raise
    try:
        result = libc.syscall(SYS_KEXEC_FILE_LOAD, kernel_fd, initrd_fd,
                              len(CMDLINE), CMDLINE, 0)
        if result != 0:
            errno = ctypes.get_errno()
            raise OSError(errno, f'kexec_file_load failed: {errno}')
    finally:
        os.close(initrd_fd)
        os.close(kernel_fd)
    result = libc.syscall(SYS_REBOOT_ARM64, MAGIC1, MAGIC2, REBOOT_KEXEC, 0)
    if result != 0:
        errno = ctypes.get_errno()
        raise OSError(errno, f'REBOOT_KEXEC failed: {errno}')
    return result
