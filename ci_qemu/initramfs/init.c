// SPDX-License-Identifier: GPL-2.0
//
// /vxtux/init -- init statis arm64 untuk initramfs BAWAAN kernel Artix UMS512.
//
// Tugas (2026-12-14, desain ulang):
//   1. Cari rootfs ext4 berlabel VXTUX_ROOT secara OTOMATIS:
//        a. di dalam partisi `super` (ruang kosong setelah partisi logis
//           Android): superblock ext4 dipindai per 1 MiB, lalu dipasang lewat
//           loop dengan offset + sizelimit (metadata LP Android tidak diubah);
//        b. di partisi lain mana pun (mmcblk*, sd* = flashdisk USB OTG).
//      Mode super penuh: bila super sendiri ext4 VXTUX_ROOT sejak offset 0,
//      langsung di-mount tanpa loop dan area log ujung super tidak disentuh.
//   2. Mount RW, tulis laporan boot (+ dmesg initramfs) ke
//      /var/log/vxtux-initramfs.log di rootfs, lalu switch_root ke dinit.
//   3. Kalau rootfs TIDAK ditemukan: tulis laporan ke area log 4 MiB di ujung
//      `super`, lalu FAILSAFE kembali ke Android: salinan boot Android di
//      `boot_b` (diverifikasi CRC32 dari penanda VXBK1 di area log) ditulis ke
//      `boot_a`, lalu reboot.
//
// Init lama menulis laporan mentah ke partisi `cache` (offset 4 MiB) dan
// cmdline memakai pstore_blk di partisi yang sama, padahal Android me-mount
// /cache sebagai ext4: setiap boot Linux merusaknya. Keduanya dihapus.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <unistd.h>

#define ROOT_LABEL     "VXTUX_ROOT"
#define MIB            (1024ULL * 1024ULL)
#define LOGAREA_SIZE   (4 * MIB)          /* ujung super: penanda + laporan */
#define LOG_MAX        (1024 * 1024)
#define REPORT_MAX     (2 * 1024 * 1024)
#define WAIT_SUPER_S   20                 /* tunggu eMMC/USB muncul */
#define FAILSAFE_S     30                 /* jeda sebelum kembali ke Android */

static char *report;
static size_t report_len;
static int console_fd = -1;

/* ---------- keluaran ---------- */

static void con(const char *s)
{
	if (console_fd >= 0)
		write(console_fd, s, strlen(s));
}

static void rep(const char *s)
{
	size_t n = strlen(s);

	if (!report || report_len + n >= REPORT_MAX)
		return;
	memcpy(report + report_len, s, n);
	report_len += n;
	report[report_len] = 0;
}

static void both(const char *s)
{
	con(s);
	rep(s);
}

static void both_fmt(const char *fmt, ...)
{
	char b[1024];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	both(b);
}

static void rep_dmesg(void)
{
	char *b = malloc(LOG_MAX);
	int n;

	if (!b)
		return;
	n = klogctl(3 /* SYSLOG_ACTION_READ_ALL */, b, LOG_MAX - 1);
	if (n > 0) {
		b[n] = 0;
		rep("----- dmesg (initramfs) -----\n");
		rep(b);
		rep("\n----- akhir dmesg -----\n");
	}
	free(b);
}

/* ---------- blok & partisi ---------- */

/* nama partisi GPT dari /sys/class/block/<dev>/uevent (PARTNAME=...) */
static int partname_of(const char *dev, char *out, size_t len)
{
	char p[256], line[256];
	FILE *f;
	int ok = 0;

	snprintf(p, sizeof p, "/sys/class/block/%s/uevent", dev);
	f = fopen(p, "r");
	if (!f)
		return 0;
	while (fgets(line, sizeof line, f)) {
		if (!strncmp(line, "PARTNAME=", 9)) {
			snprintf(out, len, "%s", line + 9);
			out[strcspn(out, "\n")] = 0;
			ok = 1;
			break;
		}
	}
	fclose(f);
	return ok;
}

/* cari /dev/<x> yang PARTNAME-nya = name; 1 = ketemu */
static int find_by_partname(const char *name, char *dev, size_t len)
{
	DIR *d = opendir("/sys/class/block");
	struct dirent *e;
	char pn[64];
	int ok = 0;

	if (!d)
		return 0;
	while (!ok && (e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.')
			continue;
		if (partname_of(e->d_name, pn, sizeof pn) && !strcmp(pn, name)) {
			snprintf(dev, len, "/dev/%s", e->d_name);
			ok = 1;
		}
	}
	closedir(d);
	return ok;
}

static uint64_t dev_size(int fd)
{
	off_t end = lseek(fd, 0, SEEK_END);

	return end > 0 ? (uint64_t)end : 0;
}

/*
 * Superblock ext4 di offset `base`: 1 bila magic 0xEF53 dan label = ROOT_LABEL.
 * *fs_bytes = ukuran filesystem (blok * ukuran blok).
 */
static int ext4_root_at(int fd, uint64_t base, uint64_t *fs_bytes)
{
	unsigned char sb[1024];
	uint32_t lo, hi = 0, log_bs, incompat;
	uint64_t blocks;

	if (pread(fd, sb, sizeof sb, (off_t)(base + 1024)) != (ssize_t)sizeof sb)
		return 0;
	if (sb[0x38] != 0x53 || sb[0x39] != 0xEF)
		return 0;
	if (strncmp((const char *)sb + 0x78, ROOT_LABEL, 16) != 0)
		return 0;
	memcpy(&lo, sb + 0x04, 4);
	memcpy(&log_bs, sb + 0x18, 4);
	memcpy(&incompat, sb + 0x60, 4);
	if (incompat & 0x80)            /* INCOMPAT_64BIT */
		memcpy(&hi, sb + 0x150, 4);
	blocks = ((uint64_t)hi << 32) | lo;
	if (log_bs > 6)
		return 0;
	*fs_bytes = blocks * (1024ULL << log_bs);
	return 1;
}

/* pasang /dev/<super> mulai offset sebagai loop; isi loopdev */
static int setup_loop(const char *backing, uint64_t off, uint64_t size,
		      char *loopdev, size_t len)
{
	struct loop_config cfg;
	int ctl, n, bfd, lfd;

	ctl = open("/dev/loop-control", O_RDWR);
	if (ctl < 0) {
		both_fmt("  loop-control: %s\n", strerror(errno));
		return -1;
	}
	n = ioctl(ctl, LOOP_CTL_GET_FREE);
	close(ctl);
	if (n < 0) {
		both_fmt("  LOOP_CTL_GET_FREE: %s\n", strerror(errno));
		return -1;
	}
	snprintf(loopdev, len, "/dev/loop%d", n);
	bfd = open(backing, O_RDWR);
	lfd = open(loopdev, O_RDWR);
	if (bfd < 0 || lfd < 0) {
		both_fmt("  open %s/%s: %s\n", backing, loopdev, strerror(errno));
		return -1;
	}
	memset(&cfg, 0, sizeof cfg);
	cfg.fd = bfd;
	cfg.info.lo_offset = off;
	cfg.info.lo_sizelimit = size;
	snprintf((char *)cfg.info.lo_file_name, LO_NAME_SIZE, "%s", backing);
	if (ioctl(lfd, LOOP_CONFIGURE, &cfg) < 0) {
		both_fmt("  LOOP_CONFIGURE: %s\n", strerror(errno));
		close(bfd);
		close(lfd);
		return -1;
	}
	close(bfd);
	close(lfd);
	return 0;
}

static int try_mount(const char *dev)
{
	mkdir("/newroot", 0755);
	if (mount(dev, "/newroot", "ext4", 0, "") != 0) {
		both_fmt("  mount %s: %s\n", dev, strerror(errno));
		return -1;
	}
	if (access("/newroot/sbin/init", F_OK) == 0 ||
	    access("/newroot/init", F_OK) == 0 ||
	    access("/newroot/usr/bin/dinit", F_OK) == 0)
		return 0;
	both_fmt("  %s ter-mount tapi tidak ada init\n", dev);
	umount("/newroot");
	return -1;
}

/* a. rootfs di ruang kosong super */
static int root_in_super(const char *super, char *rootdev, size_t len)
{
	int fd = open(super, O_RDONLY);
	uint64_t size, off, fs;

	if (fd < 0)
		return -1;
	size = dev_size(fd);
	/* mode super penuh: seluruh super = ext4 VXTUX_ROOT, tanpa Android */
	if (ext4_root_at(fd, 0, &fs)) {
		close(fd);
		both_fmt("  %s: seluruh super = %s (%llu MiB)\n", super, ROOT_LABEL,
			 (unsigned long long)(fs / MIB));
		snprintf(rootdev, len, "%s", super);
		return try_mount(super);
	}
	both_fmt("  super %s: %llu MiB, memindai superblock ext4 per 1 MiB\n",
		 super, (unsigned long long)(size / MIB));
	for (off = MIB; off + 2 * MIB <= size; off += MIB) {
		if (!ext4_root_at(fd, off, &fs))
			continue;
		close(fd);
		both_fmt("  %s ditemukan di offset %llu MiB, ukuran fs %llu MiB\n",
			 ROOT_LABEL, (unsigned long long)(off / MIB),
			 (unsigned long long)(fs / MIB));
		if (off + fs > size - LOGAREA_SIZE) {
			both("  fs menabrak area log ujung super: ditolak\n");
			return -1;
		}
		if (setup_loop(super, off, fs, rootdev, len) != 0)
			return -1;
		return try_mount(rootdev);
	}
	close(fd);
	both("  tidak ada rootfs di super\n");
	return -1;
}

/* b. partisi lain / flashdisk USB berlabel VXTUX_ROOT */
static int root_on_partition(char *rootdev, size_t len)
{
	DIR *d = opendir("/sys/class/block");
	struct dirent *e;
	uint64_t fs;
	int rc = -1;

	if (!d)
		return -1;
	while ((e = readdir(d)) != NULL) {
		char dev[96];
		int fd;

		if (strncmp(e->d_name, "mmcblk", 6) && strncmp(e->d_name, "sd", 2))
			continue;
		snprintf(dev, sizeof dev, "/dev/%s", e->d_name);
		fd = open(dev, O_RDONLY);
		if (fd < 0)
			continue;
		if (ext4_root_at(fd, 0, &fs)) {
			close(fd);
			both_fmt("  %s berlabel %s\n", dev, ROOT_LABEL);
			if (try_mount(dev) == 0) {
				snprintf(rootdev, len, "%s", dev);
				rc = 0;
				break;
			}
			continue;
		}
		close(fd);
	}
	closedir(d);
	return rc;
}

/* ---------- area log + failsafe ---------- */

static uint32_t crc32_buf(uint32_t c, const unsigned char *p, size_t n)
{
	static uint32_t t[256];
	size_t i;

	if (!t[1]) {
		for (i = 0; i < 256; i++) {
			uint32_t v = (uint32_t)i;
			int k;

			for (k = 0; k < 8; k++)
				v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
			t[i] = v;
		}
	}
	c = ~c;
	while (n--)
		c = t[(c ^ *p++) & 0xff] ^ (c >> 8);
	return ~c;
}

/*
 * Penanda di awal area log (ditulis skrip vxboot dari Android):
 *   "VXBK1\0\0\0"  u64 ukuran_boot  u32 crc32_boot_b
 */
struct vxbk {
	char magic[8];
	uint64_t size;
	uint32_t crc;
} __attribute__((packed));

static void write_logarea(const char *super)
{
	int fd = open(super, O_RDWR);
	uint64_t size;

	if (fd < 0)
		return;
	size = dev_size(fd);
	{
		unsigned char mg[2];

		/* super berisi ext4 sejak offset 0 (mode super penuh): ujungnya
		 * milik filesystem, jangan ditimpa */
		if (pread(fd, mg, 2, 1024 + 0x38) == 2 && mg[0] == 0x53 && mg[1] == 0xEF) {
			close(fd);
			both("VXTUX: super berisi ext4, area log tidak ditulis\n");
			return;
		}
	}
	if (size > LOGAREA_SIZE && report_len < LOGAREA_SIZE - 4096) {
		pwrite(fd, report, report_len + 1, (off_t)(size - LOGAREA_SIZE + 4096));
		fsync(fd);
		both("VXTUX: laporan ditulis ke area log ujung super\n");
	}
	close(fd);
}

static void failsafe_android(const char *super)
{
	char boot_a[96], boot_b[96];
	struct vxbk m;
	unsigned char *buf;
	uint64_t size, done;
	uint32_t crc = 0;
	int sfd, bfd, afd;

	if (!super[0] || !find_by_partname("boot_a", boot_a, sizeof boot_a) ||
	    !find_by_partname("boot_b", boot_b, sizeof boot_b)) {
		both("FAILSAFE: partisi boot tidak ditemukan, berhenti di sini\n");
		return;
	}
	sfd = open(super, O_RDONLY);
	if (sfd < 0)
		return;
	size = dev_size(sfd);
	if (pread(sfd, &m, sizeof m, (off_t)(size - LOGAREA_SIZE)) != sizeof m ||
	    memcmp(m.magic, "VXBK1", 6) != 0 || m.size == 0 || m.size > 256 * MIB) {
		close(sfd);
		both("FAILSAFE: penanda VXBK1 tidak ada, tidak berani menulis boot_a\n");
		return;
	}
	close(sfd);

	bfd = open(boot_b, O_RDONLY);
	buf = malloc(MIB);
	if (bfd < 0 || !buf)
		return;
	for (done = 0; done < m.size; done += MIB) {
		size_t n = m.size - done < MIB ? (size_t)(m.size - done) : MIB;

		if (pread(bfd, buf, n, (off_t)done) != (ssize_t)n)
			break;
		crc = crc32_buf(crc, buf, n);
	}
	if (crc != m.crc) {
		both_fmt("FAILSAFE: CRC boot_b %08x != penanda %08x, dibatalkan\n",
			 crc, m.crc);
		close(bfd);
		free(buf);
		return;
	}
	both_fmt("FAILSAFE: boot_b cocok (CRC %08x). %d detik lagi boot_a "
		 "dipulihkan ke Android dan tablet reboot.\n", crc, FAILSAFE_S);
	sleep(FAILSAFE_S);
	afd = open(boot_a, O_WRONLY);
	if (afd < 0) {
		close(bfd);
		free(buf);
		return;
	}
	for (done = 0; done < m.size; done += MIB) {
		size_t n = m.size - done < MIB ? (size_t)(m.size - done) : MIB;

		if (pread(bfd, buf, n, (off_t)done) != (ssize_t)n ||
		    pwrite(afd, buf, n, (off_t)done) != (ssize_t)n) {
			both("FAILSAFE: tulis boot_a GAGAL\n");
			break;
		}
	}
	fsync(afd);
	close(afd);
	close(bfd);
	free(buf);
	sync();
	both("FAILSAFE: selesai, reboot ke Android\n");
	sleep(2);
	reboot(RB_AUTOBOOT);
}

/* ---------- switch_root ---------- */

static void save_report_in_root(void)
{
	int fd;

	mkdir("/newroot/var", 0755);
	mkdir("/newroot/var/log", 0755);
	fd = open("/newroot/var/log/vxtux-initramfs.log",
		  O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		write(fd, report, report_len);
		fsync(fd);
		close(fd);
	}
}

static void switch_root_and_exec(void)
{
	static const char *inits[] = {
		"/sbin/init", "/init", "/usr/bin/dinit", "/bin/sh", NULL
	};
	int i;

	mkdir("/newroot/dev", 0755);
	mkdir("/newroot/proc", 0755);
	mkdir("/newroot/sys", 0755);
	mount("/dev", "/newroot/dev", NULL, MS_MOVE, NULL);
	mount("/proc", "/newroot/proc", NULL, MS_MOVE, NULL);
	mount("/sys", "/newroot/sys", NULL, MS_MOVE, NULL);

	/* switch_root yang benar: root baru menggantikan / di namespace */
	if (chdir("/newroot") != 0 ||
	    mount("/newroot", "/", NULL, MS_MOVE, NULL) != 0 ||
	    chroot(".") != 0 || chdir("/") != 0) {
		con("VXTUX: switch_root gagal\n");
		return;
	}
	for (i = 0; inits[i]; i++) {
		if (access(inits[i], X_OK) != 0)
			continue;
		execl(inits[i], inits[i], (char *)NULL);
	}
	con("VXTUX: tidak ada init yang bisa dijalankan\n");
}

int main(void)
{
	char super[96] = "", rootdev[96] = "";
	struct utsname u;
	int i, found = -1;

	mount("devtmpfs", "/dev", "devtmpfs", 0, "mode=0755");
	mount("proc", "/proc", "proc", 0, "");
	mount("sysfs", "/sys", "sysfs", 0, "");
	console_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	report = calloc(1, REPORT_MAX);

	uname(&u);
	both_fmt("\n===== VXTUX initramfs: %s %s =====\n", u.release, u.version);

	/* eMMC/USB bisa terlambat muncul: tunggu super, lalu cari rootfs */
	for (i = 0; i < WAIT_SUPER_S && found != 0; i++) {
		if (!super[0])
			find_by_partname("super", super, sizeof super);
		if (super[0] && i == 0)
			both_fmt("VXTUX: super = %s\n", super);
		if (super[0])
			found = root_in_super(super, rootdev, sizeof rootdev);
		if (found != 0)
			found = root_on_partition(rootdev, sizeof rootdev);
		if (found != 0)
			sleep(1);
	}

	rep_dmesg();
	if (found == 0) {
		both_fmt("VXTUX: root = %s, pindah ke dinit\n", rootdev);
		save_report_in_root();
		switch_root_and_exec();
	}

	both("\n===== ROOTFS " ROOT_LABEL " TIDAK DITEMUKAN =====\n");
	if (super[0])
		write_logarea(super);
	sync();
	failsafe_android(super);

	for (;;)
		sleep(3600);
	return 0;
}
