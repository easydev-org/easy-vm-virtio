/* Static guest-side ALSA playback test for the evcore-snd card.
 *
 * Opens /dev/snd/pcmC1D0p (the evcore-snd card, registered by evcore.ko on the
 * virtio-snd PCI function 1af4:1059), sets 48 kHz stereo S16_LE, writes a
 * non-silent ramp through SNDRV_PCM_IOCTL_WRITEI_FRAMES and drains.  Prints
 * SND_TEST PASS on success.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sound/asound.h>

static void set_mask(struct snd_mask *m, unsigned v)
{
	memset(m, 0, sizeof(*m));
	m->bits[v / 32] |= 1u << (v % 32);
}

static void set_int(struct snd_interval *i, unsigned min, unsigned max)
{
	memset(i, 0, sizeof(*i));
	i->min = min;
	i->max = max;
	i->integer = 1;
}

int main(void)
{
	const char *dev = "/dev/snd/pcmC1D0p";
	struct snd_pcm_info info;
	struct snd_pcm_hw_params hw;
	struct snd_pcm_sw_params sw;
	struct snd_xferi xf;
	struct snd_pcm_status st;
	static int16_t buf[256 * 2];
	int fd, i, k;

	fd = open(dev, O_RDWR);
	if (fd < 0) {
		perror("open");
		return 1;
	}
	memset(&info, 0, sizeof(info));
	if (ioctl(fd, SNDRV_PCM_IOCTL_INFO, &info) < 0) {
		perror("INFO");
		return 2;
	}
	printf("SND: card=%u dev=%u id=%s name=%s sub=%u\n",
	       info.card, info.device, info.id, info.name, info.subdevice);
	if (strcmp(info.id, "evcore-snd") != 0) {
		fprintf(stderr, "wrong card id %s\n", info.id);
		return 1;
	}

	memset(&hw, 0, sizeof(hw));
	hw.rmask = ~0u;
	for (i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK; i++)
		memset(&hw.masks[i], 0xff, sizeof(hw.masks[i]));
	for (i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i++) {
		memset(&hw.intervals[i], 0, sizeof(hw.intervals[i]));
		hw.intervals[i].max = ~0u;
	}
	set_mask(&hw.masks[SNDRV_PCM_HW_PARAM_ACCESS - SNDRV_PCM_HW_PARAM_FIRST_MASK],
		 SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	set_mask(&hw.masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK],
		 SNDRV_PCM_FORMAT_S16_LE);
	set_mask(&hw.masks[SNDRV_PCM_HW_PARAM_SUBFORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK],
		 SNDRV_PCM_SUBFORMAT_STD);
	set_int(&hw.intervals[SNDRV_PCM_HW_PARAM_CHANNELS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], 2, 2);
	set_int(&hw.intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], 48000, 48000);
	set_int(&hw.intervals[SNDRV_PCM_HW_PARAM_PERIOD_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], 256, 256);
	set_int(&hw.intervals[SNDRV_PCM_HW_PARAM_BUFFER_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], 1024, 1024);
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0) {
		perror("HW_PARAMS");
		return 3;
	}
	printf("SND: hw_params ok\n");

	memset(&sw, 0, sizeof(sw));
	sw.tstamp_mode = SNDRV_PCM_TSTAMP_ENABLE;
	sw.period_step = 1;
	sw.avail_min = 256;
	sw.start_threshold = 256;
	sw.stop_threshold = 1024;
	sw.boundary = 0x7fffffff;
	if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0) {
		perror("SW_PARAMS");
		return 4;
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
		perror("PREPARE");
		return 5;
	}

	for (i = 0; i < 256; i++) {
		int16_t v = (int16_t)((i * 137) & 0x3fff);
		buf[2 * i] = v;
		buf[2 * i + 1] = v;
	}
	memset(&xf, 0, sizeof(xf));
	xf.buf = buf;
	xf.frames = 256;
	if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xf) < 0) {
		perror("WRITEI");
		return 6;
	}
	printf("SND: writei result=%ld\n", (long)xf.result);
	for (k = 0; k < 3; k++) {
		xf.frames = 256;
		if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xf) < 0) {
			perror("WRITEI2");
			return 6;
		}
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_DRAIN) < 0) {
		perror("DRAIN");
		return 7;
	}
	printf("SND: drain ok\n");
	memset(&st, 0, sizeof(st));
	if (ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &st) == 0)
		printf("SND: state=%d\n", st.state);
	close(fd);
	printf("SND_TEST PASS\n");
	return 0;
}
