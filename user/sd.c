/* Compact strictly READ-ONLY FAT32 CLI applet for /dev/sd0 (c 231:0).
 * Commands:
 *   sd info              - card type, capacity, MBR/FAT32 info, volume label
 *   sd ls [path]         - compact listing sized for 31-col /dev/ttyLCD0
 *   sd cat <path>        - stream file contents to stdout
 *   sd cp <src> <dest>   - copy file from microSD to local RAM path
 */
#include "pico.h"

#define NR_llseek_arm	140
#define SD_IOC_GET_INFO	0x80105301u	/* _IOR('S', 1, struct sd_info) */

struct sd_info {
	u32 sectors;
	u32 type;
	u32 rca;
	u32 state;
};

struct fat32 {
	int fd;
	u32 part_lba;
	u32 part_type;
	u32 spc;		/* sectors per cluster */
	u32 fat_lba;
	u32 data_lba;
	u32 root_clus;
	u32 total_sec;
	u32 fat_sec;
	u32 max_clus;
	char label[12];
	u8 sec[512];
	u8 fat_buf[512];
	u32 fat_cached;
	int fat_valid;
};

static u16 rd16(const u8 *p) { return (u16)p[0] | ((u16)p[1] << 8); }
static u32 rd32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

static int sd_read_sec(struct fat32 *f, u32 lba, u8 *buf)
{
	u64 off = (u64)lba << 9;
	u64 res = 0;
	long r = sys(NR_llseek_arm, f->fd, (u32)(off >> 32), (u32)(off & 0xffffffffu), &res, 0);
	if (r < 0)
		return (int)r;
	r = sys(NR_read, f->fd, buf, 512);
	return r == 512 ? 0 : (r < 0 ? (int)r : -5);
}

static u32 fat_next(struct fat32 *f, u32 clus)
{
	u32 off = clus * 4u;
	u32 lba = f->fat_lba + (off >> 9);

	if (clus < 2u || clus >= f->max_clus)
		return 0x0ffffff8u;
	if (!f->fat_valid || f->fat_cached != lba) {
		if (sd_read_sec(f, lba, f->fat_buf) < 0)
			return 0x0ffffff8u;
		f->fat_cached = lba;
		f->fat_valid = 1;
	}
	return rd32(f->fat_buf + (off & 511u)) & 0x0fffffffu;
}

static int fat_is_bpb(const u8 *b)
{
	u16 bps = rd16(b + 11);
	u8 spc = b[13];
	u16 rsv = rd16(b + 14);
	u8 nfats = b[16];
	u32 tot32 = rd32(b + 32);
	u32 fsz32 = rd32(b + 36);
	u32 root_c = rd32(b + 44);
	return b[510] == 0x55 && b[511] == 0xaa && bps == 512 && spc != 0 &&
	       (spc & (spc - 1)) == 0 && rsv >= 1u && nfats >= 1u &&
	       rd16(b + 22) == 0 && tot32 != 0 && fsz32 != 0 && root_c >= 2u;
}

static int fat_mount(struct fat32 *f)
{
	u32 part_lba = 0, part_type = 0, rsv, nfats, dsec;
	int i;

	f->fat_valid = 0;
	f->label[0] = 0;
	f->fd = (int)sys(NR_open, "/dev/sd0", 0 /* O_RDONLY */, 0);
	if (f->fd < 0)
		return f->fd;

	if (sd_read_sec(f, 0, f->sec) < 0) {
		sys(NR_close, f->fd);
		return -5;
	}

	if (!fat_is_bpb(f->sec)) {
		if (f->sec[510] != 0x55 || f->sec[511] != 0xaa) {
			sys(NR_close, f->fd);
			return -22;
		}
		for (i = 0; i < 4; i++) {
			const u8 *pe = f->sec + 446 + i * 16;
			u8 pt = pe[4];
			u32 lba = rd32(pe + 8);
			if (pt && lba && (pt == 0x0b || pt == 0x0c || pt == 0x1b || pt == 0x1c)) {
				part_type = pt;
				part_lba = lba;
				break;
			}
		}
		if (!part_lba) {
			for (i = 0; i < 4; i++) {
				const u8 *pe = f->sec + 446 + i * 16;
				if (pe[4] && rd32(pe + 8)) {
					part_type = pe[4];
					part_lba = rd32(pe + 8);
					break;
				}
			}
		}
		if (!part_lba || sd_read_sec(f, part_lba, f->sec) < 0 || !fat_is_bpb(f->sec)) {
			sys(NR_close, f->fd);
			return -22;
		}
	} else {
		part_type = 0xff;	/* superfloppy (no MBR) */
	}

	f->part_lba = part_lba;
	f->part_type = part_type;
	f->spc = f->sec[13];
	rsv = rd16(f->sec + 14);
	nfats = f->sec[16];
	f->fat_sec = rd32(f->sec + 36);
	f->total_sec = rd32(f->sec + 32);
	f->root_clus = rd32(f->sec + 44);
	{
		u64 fat_lba64 = (u64)part_lba + (u64)rsv;
		u64 fat_total64 = (u64)nfats * (u64)f->fat_sec;
		u64 data_lba64 = fat_lba64 + fat_total64;
		u64 meta_sec64 = (u64)rsv + fat_total64;
		u64 max_clus64;

		if (fat_lba64 > 0xffffffffull || data_lba64 > 0xffffffffull ||
		    (u64)f->total_sec <= meta_sec64) {
			sys(NR_close, f->fd);
			return -22;
		}
		dsec = (u32)((u64)f->total_sec - meta_sec64);
		max_clus64 = (u64)(dsec / f->spc) + 2ull;
		if (max_clus64 > 0x0ffffff0ull)
			max_clus64 = 0x0ffffff0ull;
		f->fat_lba = (u32)fat_lba64;
		f->data_lba = (u32)data_lba64;
		f->max_clus = (u32)max_clus64;
		if (f->root_clus < 2u || f->root_clus >= f->max_clus) {
			sys(NR_close, f->fd);
			return -22;
		}
	}

	for (i = 0; i < 11; i++)
		f->label[i] = (char)f->sec[71 + i];
	i = 11;
	while (i > 0 && f->label[i - 1] == ' ')
		i--;
	f->label[i] = 0;
	return 0;
}

static int ci_eq(const char *a, const char *b)
{
	while (*a && *b) {
		char ca = *a++, cb = *b++;
		if (ca >= 'A' && ca <= 'Z') ca += 32;
		if (cb >= 'A' && cb <= 'Z') cb += 32;
		if (ca != cb) return 0;
	}
	return *a == *b;
}

static void fmt_83(const u8 *e, char *out)
{
	int i, k = 0;
	for (i = 0; i < 8; i++) {
		if (e[i] != ' ')
			out[k++] = (char)((i == 0 && e[i] == 0x05) ? 0xe5 : e[i]);
	}
	while (k > 0 && out[k - 1] == ' ')
		k--;
	if (e[8] != ' ' || e[9] != ' ' || e[10] != ' ') {
		out[k++] = '.';
		for (i = 8; i < 11; i++) {
			if (e[i] != ' ')
				out[k++] = (char)e[i];
		}
	}
	out[k] = 0;
}

static u8 lfn_csum(const u8 *e)
{
	u8 sum = 0;
	int i;
	for (i = 0; i < 11; i++)
		sum = (u8)(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + e[i]);
	return sum;
}

static void lfn_part(const u8 *e, char *lfn, u32 max)
{
	static const u8 offs[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
	u32 seq = (e[0] & 0x1fu);
	u32 base = (seq ? seq - 1u : 0u) * 13u;
	u32 i;

	if (seq == 0 || seq > 10 || base >= max - 1u)
		return;
	for (i = 0; i < 13u && base + i < max - 1u; i++) {
		u16 ch = rd16(e + offs[i]);
		if (ch == 0 || ch == 0xffffu) {
			lfn[base + i] = 0;
			break;
		}
		lfn[base + i] = (ch < 128u) ? (char)ch : '?';
	}
}

struct dent {
	char name[132];
	u32 clus;
	u32 size;
	u8 attr;
};

static int dir_iter(struct fat32 *f, u32 dir_clus,
		    int (*cb)(const struct dent *d, void *arg), void *arg)
{
	char lfn[132];
	u32 lfn_ok = 0, lfn_expect = 0;
	u8 lfn_sum = 0;
	u32 clus = dir_clus;
	u32 limit = 1024;
	u32 s, i;

	lfn[0] = 0;
	while (clus >= 2u && clus < f->max_clus && clus < 0x0ffffff7u && limit--) {
		u64 base64 = (u64)f->data_lba + (u64)(clus - 2u) * (u64)f->spc;
		u32 base;
		if (base64 + f->spc > 0x100000000ull)
			return -5;
		base = (u32)base64;
		for (s = 0; s < f->spc; s++) {
			if (sd_read_sec(f, base + s, f->sec) < 0)
				return -5;
			for (i = 0; i < 512u; i += 32u) {
				const u8 *e = f->sec + i;
				u8 attr = e[11];

				if (e[0] == 0x00)
					return 0;
				if (e[0] == 0xe5) {
					lfn_ok = 0;
					continue;
				}
				if (attr == 0x0f) {
					u32 seq = e[0] & 0x1fu;
					if (e[0] & 0x40) {
						if (seq == 0 || seq > 10) {
							lfn_ok = 0;
							lfn_expect = 0;
						} else {
							memset(lfn, 0, sizeof(lfn));
							lfn_ok = 1;
							lfn_sum = e[13];
							lfn_part(e, lfn, sizeof(lfn));
							lfn_expect = seq - 1u;
						}
					} else if (lfn_ok && seq > 0 && seq == lfn_expect && e[13] == lfn_sum) {
						lfn_part(e, lfn, sizeof(lfn));
						lfn_expect = seq - 1u;
					} else {
						lfn_ok = 0;
						lfn_expect = 0;
					}
					continue;
				}
				if (attr & 0x08) {	/* volume label */
					lfn_ok = 0;
					lfn_expect = 0;
					continue;
				}
				{
					struct dent d;
					if (lfn_ok && lfn_expect == 0 && lfn_sum == lfn_csum(e) && lfn[0]) {
						u32 n = strlen(lfn);
						if (n >= sizeof(d.name)) n = sizeof(d.name) - 1;
						memcpy(d.name, lfn, n);
						d.name[n] = 0;
					} else {
						fmt_83(e, d.name);
					}
					lfn_ok = 0;
					lfn_expect = 0;
					d.attr = attr;
					d.clus = ((u32)rd16(e + 20) << 16) | rd16(e + 26);
					d.size = rd32(e + 28);
					if (cb(&d, arg))
						return 1;
				}
			}
		}
		clus = fat_next(f, clus);
	}
	return 0;
}

struct find_ctx {
	const char *want;
	struct dent out;
	int found;
};

static int find_cb(const struct dent *d, void *arg)
{
	struct find_ctx *fc = arg;
	if (ci_eq(d->name, fc->want)) {
		fc->out = *d;
		fc->found = 1;
		return 1;
	}
	return 0;
}

static int resolve_path(struct fat32 *f, const char *path, struct dent *out, int *is_root)
{
	u32 cur = f->root_clus;
	char part[132];
	const char *p = path ? path : "/";

	*is_root = 0;
	while (*p == '/') p++;
	if (!*p) {
		*is_root = 1;
		out->clus = f->root_clus;
		out->attr = 0x10;
		out->size = 0;
		out->name[0] = '/';
		out->name[1] = 0;
		return 0;
	}
	for (;;) {
		u32 n = 0;
		struct find_ctx fc;
		while (*p && *p != '/') {
			if (n >= sizeof(part) - 1)
				return -36;	/* -ENAMETOOLONG */
			part[n++] = *p++;
		}
		part[n] = 0;
		while (*p == '/') p++;
		if (!n)
			break;
		if (n == 1 && part[0] == '.')
			continue;
		if (n == 2 && part[0] == '.' && part[1] == '.') {
			/* Reject traversal past root cleanly */
			return -22;
		}
		fc.want = part;
		fc.found = 0;
		if (dir_iter(f, cur, find_cb, &fc) < 0)
			return -5;
		if (!fc.found)
			return -2;
		if (!*p) {
			*out = fc.out;
			return 0;
		}
		if (!(fc.out.attr & 0x10))
			return -20;
		cur = fc.out.clus ? fc.out.clus : f->root_clus;
	}
	*is_root = 1;
	out->clus = cur;
	out->attr = 0x10;
	out->size = 0;
	return 0;
}

static void print_sanitized(const char *s)
{
	for (; *s; s++) {
		u8 c = (u8)*s;
		pc((c < 32 || c == 127) ? '?' : (char)c);
	}
}

static int ls_cb(const struct dent *d, void *arg)
{
	int *cnt = arg;
	if (d->name[0] == '.' && (!d->name[1] || (d->name[1] == '.' && !d->name[2])))
		return 0;
	if (d->attr & 0x10) {
		print_sanitized(d->name);
		ps("/\n");
	} else {
		u32 len = strlen(d->name);
		print_sanitized(d->name);
		while (len++ < 18)
			pc(' ');
		pf(" %u\n", d->size);
	}
	(*cnt)++;
	return 0;
}

static int stream_file(struct fat32 *f, const struct dent *d, int out_fd)
{
	u32 left = d->size;
	u32 clus = d->clus;
	u32 steps = 0, s;
	u32 max_steps = f->max_clus;

	if (d->attr & 0x10)
		return bad("is a directory");
	while (left) {
		u64 base64;
		u32 base;
		if (clus < 2u || clus >= f->max_clus || clus >= 0x0ffffff7u)
			return bad("truncated or corrupt FAT chain");
		if (++steps > max_steps)
			return bad("FAT cluster cycle detected");
		base64 = (u64)f->data_lba + (u64)(clus - 2u) * (u64)f->spc;
		if (base64 + f->spc > 0x100000000ull)
			return fail("/dev/sd0", -5);
		base = (u32)base64;
		for (s = 0; s < f->spc && left; s++) {
			u32 n = left < 512u ? left : 512u;
			if (sd_read_sec(f, base + s, f->sec) < 0)
				return fail("/dev/sd0", -5);
			if (out_fd == 1) {
				u32 i;
				for (i = 0; i < n; i++)
					pc((char)f->sec[i]);
			} else {
				long w = sys(NR_write, out_fd, f->sec, n);
				if (w != (long)n)
					return fail("write", w < 0 ? w : -28);
			}
			left -= n;
		}
		if (left) {
			u32 next = fat_next(f, clus);
			if (next == 0x0ffffff7u)
				return bad("bad FAT cluster");
			if (next == clus)
				return bad("FAT cluster cycle detected");
			clus = next;
		}
	}
	if (out_fd == 1)
		flush();
	return 0;
}

static int sd_usage(void)
{
	ps("sd (read-only): sd info | sd ls [PATH] | sd cat PATH | sd cp SRC DEST\n");
	return 1;
}

int sd_main(int c, char **v)
{
	struct fat32 f;
	struct sd_info info;
	struct dent d;
	int is_root = 0, r, cnt = 0;
	const char *cmd;

	if (c < 2)
		return sd_usage();
	cmd = v[1];
	if (cmd[0] == '-')
		return bad("read-only tool; no flags accepted");

	r = fat_mount(&f);
	if (r < 0)
		return fail("/dev/sd0", r);

	if (!strcmp(cmd, "info")) {
		static const char *const types[3] = { "none", "SDSC", "SDHC/SDXC" };
		memset(&info, 0, sizeof(info));
		sys(NR_ioctl, f.fd, SD_IOC_GET_INFO, &info);
		pf("card: %s\n", types[info.type < 3 ? info.type : 0]);
		pf("size: %u MiB (%u sec)\n", info.sectors >> 11, info.sectors);
		pf("part: %s LBA %u\n",
		   f.part_type == 0xff ? "superfloppy" : "MBR", f.part_lba);
		pf("type: 0x%02x spc=%u\n", f.part_type, f.spc);
		pf("label: %s\n", f.label[0] ? f.label : "(none)");
		sys(NR_close, f.fd);
		return 0;
	}
	if (!strcmp(cmd, "ls")) {
		const char *p = c > 2 ? v[2] : "/";
		if (c > 3 || (c > 2 && v[2][0] == '-')) {
			sys(NR_close, f.fd);
			return sd_usage();
		}
		r = resolve_path(&f, p, &d, &is_root);
		if (r < 0) {
			sys(NR_close, f.fd);
			return fail(p, r);
		}
		if (!(d.attr & 0x10)) {
			ls_cb(&d, &cnt);
		} else {
			r = dir_iter(&f, is_root ? f.root_clus : d.clus, ls_cb, &cnt);
			if (r < 0) {
				sys(NR_close, f.fd);
				return fail(p, r);
			}
			if (!cnt)
				ps("(empty)\n");
		}
		sys(NR_close, f.fd);
		return 0;
	}
	if (!strcmp(cmd, "cat")) {
		if (c != 3 || v[2][0] == '-') {
			sys(NR_close, f.fd);
			return sd_usage();
		}
		r = resolve_path(&f, v[2], &d, &is_root);
		if (r < 0) {
			sys(NR_close, f.fd);
			return fail(v[2], r);
		}
		r = stream_file(&f, &d, 1);
		sys(NR_close, f.fd);
		return r;
	}
	if (!strcmp(cmd, "cp")) {
		int ofd;
		if (c != 4 || v[2][0] == '-' || v[3][0] == '-') {
			sys(NR_close, f.fd);
			return sd_usage();
		}
		{
			char norm[64]; u32 ni = 0, pi = 0;
			while (v[3][pi] && ni < sizeof(norm) - 1) {
				if (v[3][pi] == '/' && ni && norm[ni - 1] == '/') { pi++; continue; }
				norm[ni++] = v[3][pi++];
			}
			norm[ni] = 0;
			if (!strncmp(norm, "/dev/sd", 7)) {
				sys(NR_close, f.fd);
				return bad("SD card is read-only");
			}
		}
		r = resolve_path(&f, v[2], &d, &is_root);
		if (r < 0) {
			sys(NR_close, f.fd);
			return fail(v[2], r);
		}
		if (d.attr & 0x10) {
			sys(NR_close, f.fd);
			return bad("is a directory");
		}
		ofd = (int)sys(NR_open, v[3], 1 | 64 | 512 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
		if (ofd < 0) {
			sys(NR_close, f.fd);
			return fail(v[3], ofd);
		}
		r = stream_file(&f, &d, ofd);
		sys(NR_close, ofd);
		sys(NR_close, f.fd);
		return r;
	}

	sys(NR_close, f.fd);
	return sd_usage();
}
