/*
 * --full RECIPE OUT.png: one FULL (video) output frame through the Titan 480
 * pixel pipeline (BASE_VIDIOC_PRIVATE + 18). Included by oneshot.c.
 *
 * Recipe lines (# comments):
 *   reg OFFSET VALUE     pixel pipeline / core cfg write, in order
 *   packer N             WM packer cfg (3 = 8-bit NV12/Y, 0x15 = PLAIN16_10 LSB)
 *   size W H STRIDE      WM0 geometry (pixels, lines, bytes)
 *   chroma 1             also write WM1 (C plane, interleaved, height / 2)
 *   rup VALUE            register update command (default 0x41)
 *
 * The PNG is half size: Y as grey, or Y + interleaved C (NV12) as RGB.
 */
#include <stdlib.h>
#include <zlib.h>

#define PIX480_FULL_MAX_REGS 160
struct pix480_full_req {
	uint32_t nregs, flags, packer, width, height, stride, rup, reserved;
	uint64_t dst;
	uint32_t result[16];
	uint32_t regs[PIX480_FULL_MAX_REGS][2];
};

static uint8_t full_buf[8 << 20];
static int full_run_once(int video, const char *recipe, const char *out);

static int full_recipe(const char *path, struct pix480_full_req *req)
{
	FILE *f = fopen(path, "r");
	char line[256];

	if (!f) {
		perror(path);
		return 1;
	}
	req->packer = 3;
	req->width = 2048;
	req->height = 1536;
	req->stride = 2048;
	while (fgets(line, sizeof(line), f)) {
		unsigned long a, b, c;
		char *s = strchr(line, '#');

		if (s)
			*s = 0;
		if (sscanf(line, " reg %li %li", (long *)&a, (long *)&b) == 2) {
			if (req->nregs >= PIX480_FULL_MAX_REGS)
				goto bad;
			req->regs[req->nregs][0] = a;
			req->regs[req->nregs++][1] = b;
		} else if (sscanf(line, " packer %li", (long *)&a) == 1) {
			req->packer = a;
		} else if (sscanf(line, " size %lu %lu %lu", &a, &b, &c) == 3) {
			req->width = a;
			req->height = b;
			req->stride = c;
		} else if (sscanf(line, " chroma %lu", &a) == 1) {
			req->flags = a ? 1 : 0;
		} else if (sscanf(line, " rup %li", (long *)&a) == 1) {
			req->rup = a;
		} else if (strspn(line, " \t\r\n") != strlen(line)) {
			goto bad;
		}
	}
	fclose(f);
	return 0;
bad:
	fprintf(stderr, "bad recipe line: %s", line);
	fclose(f);
	return 1;
}

static void png_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len)
{
	uint8_t be[4] = {len >> 24, len >> 16, len >> 8, len};
	uLong crc = crc32(0, (const Bytef *)type, 4);

	if (len)
		crc = crc32(crc, data, len);
	fwrite(be, 1, 4, f);
	fwrite(type, 1, 4, f);
	if (len)
		fwrite(data, 1, len, f);
	be[0] = crc >> 24, be[1] = crc >> 16, be[2] = crc >> 8, be[3] = crc;
	fwrite(be, 1, 4, f);
}

static uint8_t clamp8(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* Sample one plane value as 8 bits: packer 3 is 8-bit, otherwise 16-bit LSB 10-bit. */
static unsigned int full_px(const uint8_t *p, const struct pix480_full_req *req,
			    unsigned int x, unsigned int y)
{
	if (req->packer == 3)
		return p[y * req->stride + x];
	return (((const uint16_t *)(p + y * req->stride))[x] & 0x3ff) >> 2;
}

static int full_png(const char *path, const struct pix480_full_req *req)
{
	unsigned int w = req->width / 2, h = req->height / 2, ch = req->flags & 1 ? 3 : 1;
	size_t row = 1 + (size_t)w * ch, raw_len = row * h;
	uint8_t *raw = malloc(raw_len), *z;
	uLongf zlen = compressBound(raw_len);
	const uint8_t *yp = full_buf, *cp = full_buf + (size_t)req->stride * req->height;
	uint8_t ihdr[13] = {w >> 24, w >> 16, w >> 8, w, h >> 24, h >> 16, h >> 8, h,
			    8, ch == 3 ? 2 : 0, 0, 0, 0};
	FILE *f;

	z = malloc(zlen);
	if (!raw || !z)
		return 1;
	for (unsigned int y = 0; y < h; y++) {
		uint8_t *o = raw + y * row;

		*o++ = 0;
		for (unsigned int x = 0; x < w; x++) {
			int Y = full_px(yp, req, 2 * x, 2 * y);

			if (ch == 1) {
				*o++ = Y;
				continue;
			}
			/* NV12: C plane interleaved U,V at half resolution. */
			int U = (int)full_px(cp, req, 2 * x, y) - 128;
			int V = (int)full_px(cp, req, 2 * x + 1, y) - 128;

			*o++ = clamp8(Y + (1436 * V >> 10));
			*o++ = clamp8(Y - ((352 * U + 731 * V) >> 10));
			*o++ = clamp8(Y + (1815 * U >> 10));
		}
	}
	if (compress2(z, &zlen, raw, raw_len, 6) != Z_OK)
		return 1;
	f = fopen(path, "wb");
	if (!f)
		return 1;
	fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
	png_chunk(f, "IHDR", ihdr, 13);
	png_chunk(f, "IDAT", z, zlen);
	png_chunk(f, "IEND", NULL, 0);
	fclose(f);
	free(raw);
	free(z);
	return 0;
}

/* Optional controls from the environment: LENS/FOCUS, SENSOR/EXPOSURE/GAIN. */
static int full_ctrl(int fd, uint32_t id, const char *name, const char *env)
{
	struct v4l2_queryctrl q = {.id = id};
	struct v4l2_control c = {.id = id};
	const char *v = getenv(env);

	if (ioctl(fd, VIDIOC_QUERYCTRL, &q))
		return 0;
	if (v)
		c.value = strtol(v, NULL, 0);
	if (v && ioctl(fd, VIDIOC_S_CTRL, &c)) {
		perror(name);
		return 1;
	}
	c.value = 0;
	ioctl(fd, VIDIOC_G_CTRL, &c);
	printf("%s=%d [%d..%d]\n", name, c.value, q.minimum, q.maximum);
	return 0;
}

static int full_run(int video, const char *recipe, const char *out)
{
	const char *lp = getenv("LENS"), *sp = getenv("SENSOR");
	int lens = lp ? open(lp, O_RDWR | O_CLOEXEC) : -1;
	int sens = sp ? open(sp, O_RDWR | O_CLOEXEC) : -1;

	if ((lp && lens < 0) || (sp && sens < 0)) {
		perror("control node");
		return 1;
	}
	if ((lens >= 0 && full_ctrl(lens, V4L2_CID_FOCUS_ABSOLUTE, "focus", "FOCUS")) ||
	    (sens >= 0 && (full_ctrl(sens, V4L2_CID_EXPOSURE, "exposure", "EXPOSURE") ||
			   full_ctrl(sens, V4L2_CID_ANALOGUE_GAIN, "gain", "GAIN"))))
		return 1;
	if (lens >= 0)
		usleep(100000);	/* let the lens settle */
	int ret = full_run_once(video, recipe, out);

	if (lens >= 0)
		close(lens);
	if (sens >= 0)
		close(sens);
	return ret;
}

static int full_run_once(int video, const char *recipe, const char *out)
{
	static struct pix480_full_req req;
	static const char *const label[16] = {
		"bus0", "bus1", "top0", "top1", "top2", "overflow", "size", "violation",
		"ipp", "rx", "ipp_irq", "camif", "diag", "ccif", "-", "timeout"};
	uint64_t sum = 0;
	unsigned int lo = 255, hi = 0, n = 0;

	if (full_recipe(recipe, &req))
		return 1;
	memset(full_buf, 0xa5, sizeof(full_buf));
	req.dst = (uintptr_t)full_buf;
	if (ioctl(video, _IOWR('V', BASE_VIDIOC_PRIVATE + 18, struct pix480_full_req), &req)) {
		perror("FULL");
		return 1;
	}
	for (int i = 0; i < 16; i++)
		if (i != 14)
			printf("%s=%#x%s", label[i], req.result[i], i == 15 ? "\n" : " ");
	for (unsigned int y = 0; y < req.height; y += 4)
		for (unsigned int x = 0; x < req.width; x += 4, n++) {
			unsigned int v = full_px(full_buf, &req, x, y);

			sum += v;
			lo = v < lo ? v : lo;
			hi = v > hi ? v : hi;
		}
	printf("Y %ux%u packer=%#x min=%u max=%u mean=%.2f\n", req.width, req.height,
	       req.packer, lo, hi, (double)sum / n);
	if (full_png(out, &req)) {
		fprintf(stderr, "PNG write failed\n");
		return 1;
	}
	printf("wrote %s\n", out);
	return req.result[15] != 0;
}
