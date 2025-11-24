/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <getopt.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>

#include "framebuffer.h"

static int verbose = 0;
static volatile bool vbl_thread_active = true;
pthread_t vbl_thread;
sem_t vbl_sem;

atomic_uint_least8_t percentage = 0;
atomic_uint_least8_t queue_seq = true;
atomic_uint_least8_t queue_pageflip = true;
atomic_uint_least8_t buf_idx = 0;
atomic_uint_least8_t flip = 0;
atomic_uint_least8_t flip_to_same_buffer = 0;
atomic_uint_least64_t pixels_to_move = 1;

atomic_uint_least64_t seq_ts = 0;
atomic_uint_least64_t next_vblank = 0;
atomic_uint_least64_t frametime = 0;
atomic_uint_least64_t emtime = 0;

#define print_verbose(...) if (verbose) printf(__VA_ARGS__)

void sequence_handler(int fd, uint64_t sequence, uint64_t ns, uint64_t user_data) {
	static uint64_t prev_ns = 0;

	queue_seq = true;

	seq_ts = ns;
	frametime = ns - prev_ns;

	prev_ns = ns;

	int64_t diff_from_prev = ns - next_vblank; // when will next vblank happen

	printf("seq: %lu, ns: %lu, frametime: %lu, seq_ts: %lu, next: %lu, diff_from_prev: %ld\n",
		sequence, ns, frametime, seq_ts, next_vblank, diff_from_prev);

	next_vblank = ns + frametime;

	//sem_post(&vbl_sem);
}

static void page_flip_handler(int fd, unsigned int frame, unsigned int sec, unsigned int usec, void *data)
{
	queue_pageflip = true;

	uint64_t timestamp = (sec * 1e6 + usec) * 1e3;
	printf("pageflip frame: %u, usec: %lu\n", frame, timestamp);
}

void* vbl_thread_func(void *ptr) {
	struct framebuffer *fb = (struct framebuffer*) ptr;

	drmEventContext evctx = { .version = DRM_EVENT_CONTEXT_VERSION,
			.vblank_handler = NULL, .page_flip_handler = page_flip_handler,
			.sequence_handler = sequence_handler };

	while (vbl_thread_active) {
		int ret;

		uint64_t seq_q = 0, user_data = 0;

		if (queue_seq) {
			ret = drmCrtcQueueSequence(fb->fd, fb->crtc->crtc_id,
					DRM_CRTC_SEQUENCE_RELATIVE, 1, &seq_q, user_data);
			queue_seq = false;

			if (ret)
				perror("drmCrtcQueueSequence failed");
		}

		if (queue_pageflip) {
			ret = drmModePageFlip(fb->fd, fb->crtc->crtc_id, fb->buffer_id[buf_idx], DRM_MODE_PAGE_FLIP_EVENT, &user_data);

			if (!flip_to_same_buffer)
				buf_idx ^= 1;

			queue_pageflip = false;

			if (ret)
				perror("drmModePageFlip failed");
		}

		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(fb->fd, &fds);
		ret = select(fb->fd + 1, &fds, NULL, NULL, NULL);

		if (ret < 0)
			perror("select failed");

		if (FD_ISSET(fb->fd, &fds))
			drmHandleEvent(fb->fd, &evctx);
	}

	return NULL;
}

void col_fill(struct framebuffer *fb, int col, int fb_idx) {
	size_t pos = 0;

	memset(fb->data[fb_idx], 0x00, fb->dumb_framebuffer[fb_idx].size);

	for (int i = 0; i < fb->res_y; i++) {
		for (int j = 0; j < 16; j++) {
			pos = (col + j) * 4 + i * (fb->res_x * 4);
			if (col + j < fb->res_x) {
				fb->data[fb_idx][pos] = 0xff;
				fb->data[fb_idx][pos + 1] = 0xff;
				fb->data[fb_idx][pos + 2] = 0xff;
				fb->data[fb_idx][pos + 3] = 0x00;
			}
		}
	}
}

void color_fill(struct framebuffer *fb, uint8_t r, uint8_t g, uint8_t b, uint8_t idx) {
	size_t pos = 0;
	struct timeval start, end;
	double t;

	gettimeofday(&start, NULL);
	for (int y = 0; y < fb->res_y; y++) {
		for (int x = 0; x < fb->res_x; x++) {
			pos = (x + y * fb->res_x) * 4;
			fb->data[idx][pos] = r;
			fb->data[idx][pos + 1] = g;
			fb->data[idx][pos + 2] = b;
			fb->data[idx][pos + 3] = 0x00;
		}
	}
	gettimeofday(&end, NULL);

	t = end.tv_sec + end.tv_usec * 1e-6 - (start.tv_sec + start.tv_usec * 1e-6);
	t *= 1000;
}

int fill_framebuffer_from_stdin(struct framebuffer *fb) {
	int ret;

	color_fill(fb, 0xff, 0x00, 0xff, 0);
	color_fill(fb, 0x00, 0xff, 0x00, 1);

	ret = drmSetMaster(fb->fd);
	if (ret) {
		printf("Could not get master role for DRM.\n");
		return ret;
	}
	drmModeSetCrtc(fb->fd, fb->crtc->crtc_id, 0, 0, 0, NULL, 0, NULL);
	drmModeSetCrtc(fb->fd, fb->crtc->crtc_id, fb->buffer_id[0], 0, 0,
			&fb->connector->connector_id, 1, fb->resolution);

	print_verbose("Set resolution: %ux%u@%u\n", fb->resolution->hdisplay,
			fb->resolution->vdisplay, fb->resolution->vrefresh);
	print_verbose("Sent image to framebuffer\n");

	sem_init(&vbl_sem, 0, 1);
	pthread_create(&vbl_thread, NULL, *vbl_thread_func, (void*) fb);

	for (int i = 0; i < fb->res_x; i += pixels_to_move) {
		uint64_t timestamp = 0;
		struct timespec now;
		struct timespec emulation_time = { .tv_sec = 0, .tv_nsec = emtime * 1e6 };

		do {
			clock_gettime(CLOCK_MONOTONIC, &now);
			timestamp = now.tv_sec * 1e9 + now.tv_nsec;
		} while (timestamp < next_vblank - frametime * ((double)percentage / 100));

		uint8_t idx_to_write_to = buf_idx ^ 1 ^ flip;

		if (emtime > 0)
			nanosleep(&emulation_time, NULL);

		col_fill(fb, i, idx_to_write_to);

		do {
			clock_gettime(CLOCK_MONOTONIC, &now);
			timestamp = now.tv_sec * 1e9 + now.tv_nsec;
		} while (timestamp > next_vblank - frametime * ((double)percentage / 100));
	}

	vbl_thread_active = false;
	pthread_join(vbl_thread, NULL);

	drmDropMaster(fb->fd);
	return 0;
}

static int list_resources(const char *dri_device) {
	int fd;
	drmModeResPtr res;

	fd = open(dri_device, O_RDWR);
	if (fd < 0) {
		printf("Could not open dri device %s\n", dri_device);
		return -EINVAL;
	}

	res = drmModeGetResources(fd);
	if (!res) {
		printf("Could not get drm resources\n");
		return -EINVAL;
	}

	printf("connectors:");
	for (int i = 0; i < res->count_connectors; i++) {
		drmModeConnectorPtr connector = 0;
		drmModeEncoderPtr encoder = 0;

		printf("\nNumber: %d ", res->connectors[i]);
		connector = drmModeGetConnectorCurrent(fd, res->connectors[i]);
		if (!connector)
			continue;

		printf("Name: %s-%u ", connector_type_name(connector->connector_type),
				connector->connector_type_id);
		printf("Encoder: %d ", connector->encoder_id);

		encoder = drmModeGetEncoder(fd, connector->encoder_id);
		if (!encoder)
			continue;

		printf("Crtc: %d", encoder->crtc_id);

		drmModeFreeEncoder(encoder);
		drmModeFreeConnector(connector);
	}

	printf("\nFramebuffers: ");
	for (int i = 0; i < res->count_fbs; i++) {
		printf("%d ", res->fbs[i]);
	}

	printf("\nCRTCs: ");
	for (int i = 0; i < res->count_crtcs; i++) {
		printf("%d ", res->crtcs[i]);
	}

	printf("\nencoders: ");
	for (int i = 0; i < res->count_encoders; i++) {
		printf("%d ", res->encoders[i]);
	}
	printf("\n");

	drmModeFreeResources(res);

	return 0;
}

static int get_resolution(const char *dri_device, const char *connector_name) {
	int err = 0;
	int fd;
	drmModeResPtr res;

	fd = open(dri_device, O_RDWR);
	if (fd < 0) {
		printf("Could not open dri device %s\n", dri_device);
		return -EINVAL;
	}

	res = drmModeGetResources(fd);
	if (!res) {
		printf("Could not get drm resources\n");
		return -EINVAL;
	}

	/* Search the connector provided as argument */
	drmModeConnectorPtr connector = 0;
	for (int i = 0; i < res->count_connectors; i++) {
		char name[32];

		connector = drmModeGetConnectorCurrent(fd, res->connectors[i]);
		if (!connector)
			continue;

		snprintf(name, sizeof(name), "%s-%u",
				connector_type_name(connector->connector_type),
				connector->connector_type_id);

		if (strncmp(name, connector_name, sizeof(name)) == 0)
			break;

		drmModeFreeConnector(connector);
		connector = 0;
	}

	if (!connector) {
		printf("Could not find matching connector %s\n", connector_name);
		return -EINVAL;
	}

	/* Get the preferred resolution */
	drmModeModeInfoPtr resolution = 0;
	for (int i = 0; i < connector->count_modes; i++) {
		resolution = &connector->modes[i];
		printf("#%d - %ux%u@%u", i, resolution->hdisplay, resolution->vdisplay,
				resolution->vrefresh);
		printf(
				" (ht: %u hs: %u he: %u hskew: %u, vt: %u  vs: %u ve: %u vscan: %u, flags: 0x%X)",
				resolution->htotal, resolution->hsync_start,
				resolution->hsync_end, resolution->hskew, resolution->vtotal,
				resolution->vsync_start, resolution->vsync_end,
				resolution->vscan, resolution->flags);
		if (resolution->type & DRM_MODE_TYPE_PREFERRED)
			printf(" - preferred");
		printf("\n");
	}

	drmModeFreeConnector(connector);
	drmModeFreeResources(res);
	close(fd);
	return err;
}

static void usage(void) {
	printf(
			"\ndrm-framebuffer [OPTIONS...]\n\n"
					"Pipe data to a framebuffer\n\n"
					"  -d dri device /dev/dri/cardN\n"
					"  -l list connectors\n"
					"  -c connector to use (HDMI-A-1, LVDS-1)\n"
					"  -r get resolution dri device and connector needs to be set\n"
					"  -v do more verbose printing\n"
					"  -s select a resolution by number when outputting data to the display.\n"
					"     A list of available resolutions can be displayed with -r.\n"
					"  -m frame delay margin equivalent, delay percentage of frame time before writing to buffer (0-100)\n"
					"  -f write to the wrong buffer (to get tearing)\n"
					"  -g always use the same buffer when flipping to get single buffer behavior\n"
					"  -x number of horizontal pixels to move line each frame\n"
					"  -y simulate emulation time (milliseconds)\n"
					"  -h show this message\n\n");
}

int main(int argc, char **argv) {
	char *dri_device = 0;
	char *connector = 0;
	int c;
	int list = 0;
	int resolution = 0;
	int selected_resolution = -1;
	int ret;

	opterr = 0;
	while ((c = getopt(argc, argv, "d:c:s:m:x:y:fglrhv")) != -1) {
		switch (c) {
		case 'd':
			dri_device = optarg;
			break;
		case 'c':
			connector = optarg;
			break;
		case 'l':
			list = 1;
			break;
		case 'r':
			resolution = 1;
			break;
		case 'h':
			usage();
			return 1;
		case 'v':
			verbose = 1;
			break;
		case 's':
			selected_resolution = atoi(optarg);
			break;
		case 'm':
			percentage = atoi(optarg);
			break;
		case 'x':
			pixels_to_move = atoi(optarg);
			break;
		case 'y':
			emtime = atoi(optarg);
			break;
		case 'f':
			flip = 1;
			break;
		case 'g':
			flip_to_same_buffer = 1;
			break;
		default:
			break;
		}
	}

	if (dri_device == 0) {
		printf("Please set a device\n");
		usage();
		return 3;
	}

	if (list) {
		return list_resources(dri_device);
	}

	if (connector == 0) {
		printf("Please set a connector\n");
		usage();
		return 4;
	}

	if (resolution) {
		return get_resolution(dri_device, connector);
	}

	struct framebuffer fb;
	memset(&fb, 0, sizeof(fb));
	ret = 1;
	if (get_framebuffer(dri_device, connector, &fb, selected_resolution) == 0) {
		if (!fill_framebuffer_from_stdin(&fb)) {
			// successfully shown.
			ret = 0;
		}
		release_framebuffer(&fb);
	}

	return ret;
}
