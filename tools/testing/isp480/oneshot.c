// SPDX-License-Identifier: GPL-2.0
/* Run only with exclusive access to the idle OV64B camera. */
#include <errno.h>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/media-bus-format.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static uint16_t frame[2048 * 1536];
#include "full-client.c"
static uint16_t reference[2048 * 1536];
static struct media_entity_desc e[5];
static const char *const names[] = {
	"ov64b ", "msm_csiphy2", "msm_csid0", "msm_vfe0_rdi0", "msm_vfe0_video0"
};

static int discover(void)
{
	for (int i = 0; i < 8; i++) {
		struct media_device_info info = {};
		struct media_entity_desc ent = {};
		char path[64];
		int fd;

		snprintf(path, sizeof(path), "/dev/media%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (ioctl(fd, MEDIA_IOC_DEVICE_INFO, &info) || strcmp(info.driver, "qcom-camss")) {
			close(fd);
			continue;
		}
		memset(e, 0, sizeof(e));
		for (;;) {
			ent.id |= MEDIA_ENT_ID_FLAG_NEXT;
			if (ioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &ent))
				break;
			ent.name[sizeof(ent.name) - 1] = 0;
			for (int j = 0; j < 5; j++)
				if (!(j ? strcmp(ent.name, names[j]) : strncmp(ent.name, names[j], 6)))
					e[j] = ent;
		}
		if (e[0].id && e[1].id && e[2].id && e[3].id && e[4].id)
			return fd;
		close(fd);
	}
	errno = ENODEV;
	return -1;
}

static int node(int n)
{
	for (int i = 0; i < 128; i++) {
		struct stat st;
		char path[64];

		snprintf(path, sizeof(path), "/dev/%s%d", n == 4 ? "video" : "v4l-subdev", i);
		if (!stat(path, &st) && major(st.st_rdev) == e[n].dev.major &&
		    minor(st.st_rdev) == e[n].dev.minor)
			return open(path, O_RDWR | O_CLOEXEC);
	}
	errno = ENODEV;
	return -1;
}

static int measure(const char *label)
{
	unsigned int lo = 65535, hi = 0;
	uint64_t sum = 0, edge = 0, squares = 0;
	const unsigned int n = 2048 * 1536;

	for (unsigned int i = 0; i < n; i++) {
		unsigned int v = frame[i];

		if (v > hi)
			hi = v;
		if (v < lo)
			lo = v;
		sum += v;
		squares += v * v;
		if (i % 2048 >= 2)
			edge += v > frame[i - 2] ? v - frame[i - 2] : frame[i - 2] - v;
	}
	double mean = (double)sum / n;

	printf("%s 2048x1536 min=%u max=%u mean=%.2f var=%.2f edge=%.2f\n",
	       label, lo, hi, mean, (double)squares / n - mean * mean, (double)edge / n);
	return hi > 1023 || hi == lo;
}

static int rdi_window(int fd, const struct v4l2_plane *p)
{
	unsigned char *base = mmap(NULL, p->length, PROT_READ, MAP_SHARED, fd, p->m.mem_offset);

	if (base == MAP_FAILED)
		return 1;
	for (unsigned int y = 0; y < 1536; y++) {
		unsigned char *src = base + (966 + y) * 5792 + 1610;

		for (unsigned int x = 0; x < 2048; x += 4, src += 5)
			for (unsigned int j = 0; j < 4; j++)
				frame[y * 2048 + x + j] = (src[j] << 2) | ((src[4] >> (2 * j)) & 3);
	}
	munmap(base, p->length);
	return measure("RDI");
}

/* Test the ordinary HAL capture format without retaining any images. */
static int rdi_check(int fd)
{
	struct v4l2_format fmt = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE};
	struct v4l2_requestbuffers req = {.count = 4, .memory = V4L2_MEMORY_MMAP,
					 .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE};
	struct v4l2_pix_format_mplane *mp = &fmt.fmt.pix_mp;
	struct pollfd wait = {.fd = fd, .events = POLLIN};
	int ret = 1;

	mp->width = 4624;
	mp->height = 3468;
	mp->pixelformat = V4L2_PIX_FMT_SBGGR10P;
	mp->field = V4L2_FIELD_NONE;
	if (ioctl(fd, VIDIOC_S_FMT, &fmt) || mp->width != 4624 || mp->height != 3468 ||
	    mp->plane_fmt[0].bytesperline != 5792 || mp->pixelformat != V4L2_PIX_FMT_SBGGR10P) {
		perror("RDI format");
		return 1;
	}
	if (ioctl(fd, VIDIOC_REQBUFS, &req)) {
		perror("RDI buffers");
		return 1;
	}
	for (unsigned int i = 0; i < req.count; i++) {
		struct v4l2_plane plane = {};
		struct v4l2_buffer b = {.type = req.type, .memory = req.memory,
					.index = i, .length = 1, .m.planes = &plane};
		if (ioctl(fd, VIDIOC_QBUF, &b)) {
			perror("RDI queue");
			goto release;
		}
	}
	if (ioctl(fd, VIDIOC_STREAMON, &req.type)) {
		perror("RDI start");
		goto release;
	}
	for (unsigned int i = 0; i < 3; i++) {
		struct v4l2_plane plane = {};
		struct v4l2_buffer b = {.type = req.type, .memory = req.memory,
					.length = 1, .m.planes = &plane};
		if (poll(&wait, 1, 2000) <= 0 || !(wait.revents & POLLIN) ||
		    ioctl(fd, VIDIOC_DQBUF, &b) || (b.flags & V4L2_BUF_FLAG_ERROR) ||
		    plane.bytesused != 5792 * 3468 || (i == 2 && rdi_window(fd, &plane)) ||
		    ioctl(fd, VIDIOC_QBUF, &b)) {
			fprintf(stderr, "RDI failed at frame %u (%u bytes)\n", i, plane.bytesused);
			goto stop;
		}
	}
	ret = 0;
	puts("RDI 3 frames OK 4624x3468 packed RAW10");
stop:
	if (ioctl(fd, VIDIOC_STREAMOFF, &req.type))
		ret = 1;
release:
	req.count = 0;
	if (ioctl(fd, VIDIOC_REQBUFS, &req))
		ret = 1;
	return ret;
}

/* Compare successive exposures in memory. Report no pixel values or images. */
static void compare(void)
{
	double x = 0, y = 0, xx = 0, yy = 0, xy = 0, abs_err = 0;
	const unsigned int n = 2048 * 1536;

	for (unsigned int i = 0; i < n; i++) {
		double a = reference[i], b = frame[i];

		x += a;
		y += b;
		xx += a * a;
		yy += b * b;
		xy += a * b;
		abs_err += a > b ? a - b : b - a;
	}
	double cov = n * xy - x * y;
	double denom = (n * xx - x * x) * (n * yy - y * y);

	if (denom > 0)
		printf("RDI vs PIX Pearson=%.6f MAE=%.3f\n", cov / __builtin_sqrt(denom),
		       abs_err / n);
}

int main(int argc, char **argv)
{
	struct media_link_desc route[2] = {};
	struct v4l2_subdev_format old[4] = {};
	int sub[4] = {-1, -1, -1, -1};
	int fd = discover(), video = -1, links = 0, changed = 0, result = 1;
	uint64_t dest = (uintptr_t)frame;


	if (fd < 0 || (video = node(4)) < 0) {
		perror("discover");
		goto out;
	}
	if (argc == 2 && !strcmp(argv[1], "--probe")) {
		puts("OV64B graph present");
		result = 0;
		goto out;
	}
	if (!(argc == 4 && !strcmp(argv[1], "--full")) &&
	    (argc != 2 || (strcmp(argv[1], "--capture") && strcmp(argv[1], "--rdi") &&
			   strcmp(argv[1], "--compare")))) {
		fprintf(stderr, "Use --probe, --rdi, --capture, --compare or --full RECIPE OUT.png\n");
		goto out;
	}
	for (int i = 1; i <= 2; i++) {
		struct media_link_desc list[64] = {};
		struct media_pad_desc pads[16] = {};
		struct media_links_enum query = {.entity = e[i].id, .links = list, .pads = pads};

		if (e[i].links > 64 || e[i].pads > 16 || ioctl(fd, MEDIA_IOC_ENUM_LINKS, &query))
			goto out;
		for (int j = 0; j < e[i].links; j++) {
			if (list[j].source.entity != e[i].id)
				continue;
			if (list[j].flags & MEDIA_LNK_FL_ENABLED) {
				fprintf(stderr, "Route already active, aborting\n");
				goto out;
			}
			if (list[j].sink.entity == e[i + 1].id && list[j].source.index == 1)
				route[i - 1] = list[j];
		}
		if (!route[i - 1].source.entity)
			goto out;
	}
	for (; links < 2; links++) {
		route[links].flags = MEDIA_LNK_FL_ENABLED;
		if (ioctl(fd, MEDIA_IOC_SETUP_LINK, &route[links])) {
			perror("link");
			goto out;
		}
	}
	for (int i = 0; i < 4; i++) {
		struct v4l2_subdev_format fmt = {.which = V4L2_SUBDEV_FORMAT_ACTIVE};

		sub[i] = node(i);
		old[i].which = V4L2_SUBDEV_FORMAT_ACTIVE;
		if (sub[i] < 0 || ioctl(sub[i], VIDIOC_SUBDEV_G_FMT, &old[i]))
			goto out;
		fmt.format.width = 4624;
		fmt.format.height = 3468;
		fmt.format.field = V4L2_FIELD_NONE;
		fmt.format.code = MEDIA_BUS_FMT_SBGGR10_1X10;
		if (ioctl(sub[i], VIDIOC_SUBDEV_S_FMT, &fmt)) {
			perror("set format");
			goto out;
		}
		changed++;
		if (fmt.format.width != 4624 || fmt.format.height != 3468 ||
		    fmt.format.code != MEDIA_BUS_FMT_SBGGR10_1X10)
			goto out;
	}
	if (!strcmp(argv[1], "--rdi")) {
		result = rdi_check(video);
		goto out;
	}
	if (!strcmp(argv[1], "--full")) {
		result = full_run(video, argv[2], argv[3]);
		goto out;
	}
	if (!strcmp(argv[1], "--compare")) {
		if (rdi_check(video))
			goto out;
		memcpy(reference, frame, sizeof(frame));
		memset(frame, 0, sizeof(frame));
	}
	if (ioctl(video, _IOW('V', BASE_VIDIOC_PRIVATE + 17, __u64), &dest)) {
		perror("RAW_DUMP");
		goto out;
	}
	result = measure("RAW_DUMP");
	if (!result && !strcmp(argv[1], "--compare"))
		compare();
out:
	for (int i = changed - 1; i >= 0; i--)
		if (ioctl(sub[i], VIDIOC_SUBDEV_S_FMT, &old[i]))
			result = 1;
	for (int i = 0; i < 4; i++)
		if (sub[i] >= 0)
			close(sub[i]);
	while (links) {
		route[--links].flags = 0;
		if (ioctl(fd, MEDIA_IOC_SETUP_LINK, &route[links]))
			result = 1;
	}
	if (video >= 0)
		close(video);
	if (fd >= 0)
		close(fd);
	return result;
}
