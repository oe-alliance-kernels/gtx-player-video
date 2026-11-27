// SPDX-License-Identifier: GPL-2.0-only
/* Enigma2 file playback over the Dream frame ABI and the SM1 main video plane. */
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/amlogic/media/frame_sync/timestamp.h>
#include <linux/amlogic/media/frame_sync/tsync.h>
#include "streambuf.h"
#include "vdec.h"
#include "amports_gate.h"
enum { PLAYER_VIDEO_STOP_EVENT = VIDEO_STOP };
#include <linux/dvb/video.h>

struct player_info {
	u32 format, width, height, rate, extra, status, ratio;
	u64 param, ratio64;
};

struct player_frame {
	u64 pts;
	s64 bytes[8];
	const u8 __user *data[8];
	int physical[8];
};

#define SET_FRAME _IOWR('o', 64, struct player_frame)
#define SET_SYSINFO _IOWR('o', 65, struct player_info)
#ifndef VIDEO_GET_FRAME_RATE
#define VIDEO_GET_FRAME_RATE _IOR('o', 56, unsigned int)
#endif
#define MAX_AU (16U * 1024 * 1024)
#define EVENT_PTS_VALID 0x20

struct player {
	struct mutex lock;
	wait_queue_head_t wait;
	struct player_info info;
	struct stream_port_s port;
	struct vdec_s *vdec;
	int format, previous_mode;
	bool clock_started;
	bool memory, playing, frozen, notified, event, hevc;
};

static DEFINE_MUTEX(owner_lock);
static DECLARE_WAIT_QUEUE_HEAD(frame_space);
static struct player *owner;
extern void set_video_enabled(u32 value, u32 index);

static int codec_format(unsigned long type)
{
	switch (type) {
	case 0: return VFORMAT_MPEG12;
	case 1: return VFORMAT_H264;
	case 3: return VFORMAT_VC1;
	case 4: return VFORMAT_MPEG4;
	case 5: return VFORMAT_MJPEG;
	case 7: return VFORMAT_AVS;
	case 15: return VFORMAT_AVS2;
	case 22: return VFORMAT_HEVC;
	case 23: return VFORMAT_VP9;
	default: return -EINVAL;
	}
}

static void stop_decoder(struct player *p)
{
	if (!p->vdec)
		return;
	if (p->frozen)
		tsync_avevent(VIDEO_PAUSE, 0);
	vdec_release(p->vdec);
	p->vdec = NULL;
	if (p->clock_started) {
		tsync_avevent(PLAYER_VIDEO_STOP_EVENT, 0);
		tsync_set_mode(p->previous_mode);
		p->clock_started = false;
	}
	vdec_poweroff(p->hevc ? VDEC_HEVC : VDEC_1);
	amports_switch_gate("vdec", 0);
	p->notified = p->event = false;
	mutex_lock(&owner_lock);
	owner = NULL;
	mutex_unlock(&owner_lock);
}

static int start_decoder(struct player *p)
{
	struct vdec_s *vdec;
	int ret;

	if (p->vdec)
		return 0;
	if (!p->memory || !p->playing || p->format < 0)
		return -EINVAL;
	mutex_lock(&owner_lock);
	if (owner) {
		mutex_unlock(&owner_lock);
		return -EBUSY;
	}
	owner = p;
	mutex_unlock(&owner_lock);
	p->hevc = p->format == VFORMAT_HEVC || p->format == VFORMAT_VP9 ||
		  p->format == VFORMAT_AVS2;
	memset(&p->port, 0, sizeof(p->port));
	p->port.name = "gtx-player";
	p->port.type = PORT_TYPE_VIDEO | PORT_TYPE_ES | PORT_TYPE_FRAME |
		       PORT_TYPE_DECODER_SCHED | (p->hevc ? PORT_TYPE_HEVC : 0);
	p->port.vformat = p->format;
	p->port.flag = PORT_FLAG_IN_USE | PORT_FLAG_TSYNC;
	vdec = vdec_create(&p->port, NULL);
	if (!vdec) {
		ret = -ENOMEM;
		goto release_owner;
	}
	vdec_set_format(vdec, p->format);
	vdec->sys_info->format = p->info.format;
	vdec->sys_info->width = p->info.width;
	vdec->sys_info->height = p->info.height;
	vdec->sys_info->rate = p->info.rate;
	vdec_set_video_path(vdec, FRAME_BASE_PATH_TUNNEL_MODE);
	amports_switch_gate("vdec", 1);
	vdec_poweron(p->hevc ? VDEC_HEVC : VDEC_1);
	ret = vdec_init(vdec, (u64)p->info.width * p->info.height > 1920U * 1088, false);
	if (ret >= 0)
		ret = vdec_connect(vdec);
	if (ret < 0) {
		vdec_release(vdec);
		vdec_poweroff(p->hevc ? VDEC_HEVC : VDEC_1);
		amports_switch_gate("vdec", 0);
		goto release_owner;
	}
	p->vdec = vdec;
	set_video_enabled(1, 0);
	return 0;
release_owner:
	mutex_lock(&owner_lock);
	owner = NULL;
	mutex_unlock(&owner_lock);
	return ret;
}

static bool frame_queue_ready(struct player *p)
{
	return !p->frozen && (!p->vdec ||
		(READ_ONCE(p->vdec->input.have_frame_num) < 16 &&
		 vdec_input_level(&p->vdec->input) <= (8U << 20)));
}

static void frame_consumed(void *priv, u32 queued)
{
	wake_up_interruptible_poll(&frame_space, EPOLLOUT | EPOLLWRNORM);
}

static int submit(struct player *p, const struct player_frame *frame)
{
	size_t i, total = 0, offset = 0;
	u8 *data;
	int ret;

	if (!p->playing || !p->memory)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(frame->bytes); i++) {
		if (frame->bytes[i] < 0 || frame->bytes[i] > MAX_AU - total ||
		    (frame->bytes[i] && frame->physical[i]))
			return -EINVAL;
		total += frame->bytes[i];
	}
	if (!total) {
		if (p->vdec)
			vdec_set_eos(p->vdec, true);
		return 0;
	}
	ret = start_decoder(p);
	if (ret)
		return ret;
	if (!frame_queue_ready(p))
		return -EAGAIN;
	data = kvmalloc(total, GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(frame->bytes); i++) {
		if (frame->bytes[i] && copy_from_user(data + offset, frame->data[i], frame->bytes[i])) {
			ret = -EFAULT;
			goto out;
		}
		offset += frame->bytes[i];
	}
	if (frame->pts != U64_MAX) {
		if (!p->clock_started) {
			/* A file has no tuner PCR. Start the shared output clock at
			 * its first presentation timestamp, including timestamp zero. */
			p->previous_mode = tsync_get_mode();
			tsync_set_mode(TSYNC_MODE_VMASTER);
			timestamp_vpts_set((u32)frame->pts);
			tsync_avevent(VIDEO_START, (u32)frame->pts);
			if (!timestamp_apts_get())
				timestamp_pcrscr_set((u32)frame->pts);
			timestamp_pcrscr_enable(1);
			p->clock_started = true;
		}
		vdec_set_pts(p->vdec, (u32)frame->pts);
	}
	ret = vdec_write_vframe(p->vdec, (const char *)data, total, frame_consumed, NULL, NULL);
	if (ret > 0 && !p->notified) {
		p->event = p->notified = true;
		wake_up_interruptible(&p->wait);
	}
out:
	kvfree(data);
	return ret;
}

static long player_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct player *p = file->private_data;
	void __user *user = (void __user *)arg;
	struct player_frame frame;
	struct player_info info;
	struct video_event event = { .type = EVENT_PTS_VALID };
	video_size_t size;
	u64 pts;
	u32 rate;
	int ret = 0;

	mutex_lock(&p->lock);
	switch (cmd) {
	case VIDEO_SELECT_SOURCE:
		if (arg != VIDEO_SOURCE_MEMORY && arg != VIDEO_SOURCE_DEMUX) {
			ret = -EINVAL;
			break;
		}
		if (arg == VIDEO_SOURCE_DEMUX)
			stop_decoder(p);
		p->memory = arg == VIDEO_SOURCE_MEMORY;
		break;
	case SET_SYSINFO:
		if (copy_from_user(&info, user, sizeof(info)))
			ret = -EFAULT;
		else if (info.param || info.width > 4096 || info.height > 2304 || info.format > 32)
			ret = -EINVAL;
		else {
			stop_decoder(p);
			p->info = info;
		}
		break;
	case VIDEO_SET_STREAMTYPE:
		ret = codec_format(arg);
		if (ret >= 0) {
			if (ret != p->format)
				stop_decoder(p);
			p->format = ret;
			ret = 0;
		}
		break;
	case VIDEO_PLAY:
		p->playing = true;
		wake_up_interruptible(&p->wait);
		break;
	case VIDEO_STOP:
		stop_decoder(p);
		p->playing = p->frozen = false;
		break;
	case VIDEO_SLOWMOTION:
	case VIDEO_FAST_FORWARD:
		ret = arg ? -EOPNOTSUPP : 0;
		break;
	case VIDEO_FREEZE:
	case VIDEO_CONTINUE:
		p->frozen = cmd == VIDEO_FREEZE;
		if (p->vdec)
			tsync_avevent(VIDEO_PAUSE, p->frozen);
		wake_up_interruptible(&p->wait);
		break;
	case VIDEO_CLEAR_BUFFER:
		stop_decoder(p);
		wake_up_interruptible(&p->wait);
		break;
	case SET_FRAME:
		ret = copy_from_user(&frame, user, sizeof(frame)) ? -EFAULT : submit(p, &frame);
		break;
	case VIDEO_GET_PTS:
		pts = p->vdec ? timestamp_vpts_get() : 0;
		ret = copy_to_user(user, &pts, sizeof(pts)) ? -EFAULT : 0;
		break;
	case VIDEO_GET_SIZE:
		size = (video_size_t){ .w = p->info.width, .h = p->info.height, .aspect_ratio = VIDEO_FORMAT_16_9 };
		ret = !size.w ? -EAGAIN : (copy_to_user(user, &size, sizeof(size)) ? -EFAULT : 0);
		break;
	case VIDEO_GET_FRAME_RATE:
		rate = p->info.rate ? 96000000 / p->info.rate : 0;
		ret = !rate ? -EAGAIN : (copy_to_user(user, &rate, sizeof(rate)) ? -EFAULT : 0);
		break;
	case VIDEO_GET_EVENT:
		if (!p->event)
			ret = -EAGAIN;
		else if (copy_to_user(user, &event, sizeof(event)))
			ret = -EFAULT;
		else
			p->event = false;
		break;
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&p->lock);
	return ret;
}

static int player_open(struct inode *inode, struct file *file)
{
	struct player *p = kzalloc(sizeof(*p), GFP_KERNEL);

	if (!p)
		return -ENOMEM;
	mutex_init(&p->lock);
	init_waitqueue_head(&p->wait);
	p->format = -1;
	file->private_data = p;
	return 0;
}

static int player_release(struct inode *inode, struct file *file)
{
	struct player *p = file->private_data;

	stop_decoder(p);
	kfree(p);
	return 0;
}

static __poll_t player_poll(struct file *file, poll_table *wait)
{
	struct player *p = file->private_data;
	__poll_t mask;

	poll_wait(file, &p->wait, wait);
	poll_wait(file, &frame_space, wait);
	mutex_lock(&p->lock);
	mask = p->event ? EPOLLIN | EPOLLPRI : 0;
	if (p->memory && p->playing && p->format >= 0 && frame_queue_ready(p))
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&p->lock);
	return mask;
}

static const struct file_operations ops = {
	.owner = THIS_MODULE, .open = player_open, .release = player_release,
	.unlocked_ioctl = player_ioctl, .poll = player_poll, .llseek = no_llseek,
};

static struct miscdevice player_device = {
	.minor = MISC_DYNAMIC_MINOR, .name = "gtx-player-video0",
	.nodename = "dvb/adapter0/video0", .mode = 0660, .fops = &ops,
};

module_misc_device(player_device);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GTX main video plane for Enigma2 frame-based file players");
