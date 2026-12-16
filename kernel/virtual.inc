// SPDX-License-Identifier: GPL-2.0-only
// Built into arch/ish only. Linux owns the split rings. The host broker
// receives bounded copies, never a pointer into a descriptor or a task.
#include <linux/device/faux.h>
#include <linux/dma-mapping.h>
#include <linux/input.h>
#include <linux/virtio.h>
#include <linux/virtio_ids.h>
#include <user/irq.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <linux/virtio_gpu.h>
#include <linux/virtio_input.h>
#include "Services.h"

extern unsigned kotux_service_features(void);
extern void kotux_gpu_unbind(void);
extern int kotux_service_submit(unsigned, unsigned, u64, const void *, unsigned, unsigned,
                                 struct kotux_service_token *);
extern int kotux_service_collect(struct kotux_service_token, void *, unsigned *, int);
extern int kotux_service_ready(struct kotux_service_token);
extern void machine_ram_output(void *, size_t);

#include "audio.inc"

#define KOTUX_VQ_SIZE 64
struct kotux_queue {
	struct virtqueue *vq;
	struct kotux_service_token token;
	struct delayed_work work;
	u16 seen;
	bool stopped;
	u8 *scratch;
};
struct kotux_virtio_device {
	struct virtio_device dev;
	struct kotux_queue queue[2];
	u8 status;
	union {
		struct virtio_input_config input;
		struct virtio_gpu_config gpu;
	} cfg;
};
static struct kotux_virtio_device *kotux_devices[2];
// Serialize IRQ and kick scheduling against unbind. Never wait for a worker
// under this lock. A worker may itself cause the next kick.
static DEFINE_SPINLOCK(kotux_lock);

static struct kotux_virtio_device *kotux_dev(struct virtio_device *v)
{
	return container_of(v, struct kotux_virtio_device, dev);
}

static bool kotux_gpu(struct virtio_device *v)
{
	return v->id.device == VIRTIO_ID_GPU;
}

// Validate every scatterlist extent, including crossing the last RAM byte.
// Reject cycles, indirect tables and interleaved directions. No descriptor
// is retained across a wait. Reread it when the result is ready.
static int kotux_chain(struct kotux_queue *q, unsigned head, unsigned *size,
		    unsigned *capacity, bool write)
{
	const struct vring *vr = virtqueue_get_vring(q->vq);
	unsigned n = 0, in = 0, out = 0;
	bool writable = false;

	for (;;) {
		struct vring_desc d;
		if (head >= vr->num || ++n > vr->num)
			return -EINVAL;
		d = vr->desc[head];
		if ((d.flags & ~(VRING_DESC_F_WRITE | VRING_DESC_F_NEXT)) ||
		    d.addr > ish_phys_size || d.len > ish_phys_size - d.addr)
			return -EINVAL;
		if (d.flags & VRING_DESC_F_WRITE) {
			unsigned copied;
			writable = true;
			if (d.len > KOTUX_SERVICE_BYTES - out)
				return -EMSGSIZE;
			copied = write && out < *size ? min_t(unsigned, d.len, *size - out) : 0;
			if (copied) {
				void *dst = __va(d.addr);
				machine_ram_output(dst, copied);
				memcpy(dst, q->scratch + out, copied);
			}
			out += d.len;
		} else {
			if (writable || d.len > KOTUX_SERVICE_BYTES - in)
				return -EMSGSIZE;
			if (!write)
				memcpy(q->scratch + in, __va(d.addr), d.len);
			in += d.len;
		}
		if (!(d.flags & VRING_DESC_F_NEXT))
			break;
		head = d.next;
	}
	if (write)
		return *size <= out ? 0 : -EMSGSIZE;
	*size = in;
	*capacity = out;
	return 0;
}

static int kotux_gpu_command(struct kotux_queue *q, unsigned n, u32 *op, u64 *resource)
{
	struct virtio_gpu_ctrl_hdr *h = (void *)q->scratch;
	struct virtio_gpu_resource_attach_backing *a = (void *)h;

	if (n < sizeof(*h))
		return -EINVAL;
	*op = h->type;
	switch (*op) {
	case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING: {
		struct virtio_gpu_mem_entry *e = (void *)(a + 1);
		u32 i;
		if (n < sizeof(*a) || a->nr_entries > (n - sizeof(*a)) / sizeof(*e))
			return -EINVAL;
		for (i = 0; i < a->nr_entries; ++i)
			if (e[i].addr >= ish_phys_size || e[i].length > ish_phys_size - e[i].addr)
				return -EINVAL;
		fallthrough;
	}
	case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D:
	case VIRTIO_GPU_CMD_RESOURCE_UNREF:
	case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING:
		if (n < sizeof(*a))
			return -EINVAL;
		*resource = a->resource_id;
		break;
	case VIRTIO_GPU_CMD_RESOURCE_FLUSH:
		if (n < sizeof(struct virtio_gpu_resource_flush))
			return -EINVAL;
		*resource = ((struct virtio_gpu_resource_flush *)h)->resource_id;
		break;
	case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D:
		if (n < sizeof(struct virtio_gpu_transfer_to_host_2d))
			return -EINVAL;
		*resource = ((struct virtio_gpu_transfer_to_host_2d *)h)->resource_id;
		break;
	case VIRTIO_GPU_CMD_SET_SCANOUT:
		if (n < sizeof(struct virtio_gpu_set_scanout))
			return -EINVAL;
		*resource = ((struct virtio_gpu_set_scanout *)h)->resource_id;
		break;
	}
	return 0;
}

static void kotux_complete(struct kotux_queue *q, unsigned head, unsigned n)
{
	const struct vring *vr = virtqueue_get_vring(q->vq);
	struct vring_used_elem *used = &vr->used->ring[q->seen % vr->num];

	if (n && kotux_chain(q, head, &n, NULL, true))
		n = 0;
	used->id = head;
	used->len = n;
	smp_wmb();
	q->seen++;
	WRITE_ONCE(vr->used->idx, q->seen);
	vring_interrupt(4, q->vq);
}

static bool kotux_input_valid(const struct virtio_input_event *e)
{
	switch (e->type) {
	case EV_SYN:
		return e->code == SYN_REPORT && !e->value;
	case EV_KEY:
		return ((e->code > 0 && e->code <= KEY_COMPOSE) ||
			(e->code >= BTN_LEFT && e->code <= BTN_MIDDLE)) && e->value <= 2;
	case EV_REL:
		return e->code == REL_X || e->code == REL_Y || e->code == REL_WHEEL;
	default:
		return false;
	}
}

static bool kotux_response_valid(u32 op, struct virtio_gpu_ctrl_hdr *r, unsigned n)
{
	if (n < sizeof(*r))
		return false;
	if (r->type >= VIRTIO_GPU_RESP_ERR_UNSPEC && r->type <= VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)
		return n == sizeof(*r);
	if (op == VIRTIO_GPU_CMD_GET_DISPLAY_INFO)
		return r->type == VIRTIO_GPU_RESP_OK_DISPLAY_INFO &&
		       n == sizeof(struct virtio_gpu_resp_display_info);
	return r->type == VIRTIO_GPU_RESP_OK_NODATA && n == sizeof(*r);
}

static void kotux_run(struct work_struct *work)
{
	struct kotux_queue *q = container_of(to_delayed_work(work), struct kotux_queue, work);
	struct virtqueue *vq;
	const struct vring *vr;
	bool gpu;
	unsigned budget;

	if (READ_ONCE(q->stopped))
		return;
	vq = q->vq;
	vr = virtqueue_get_vring(vq);
	gpu = kotux_gpu(vq->vdev);
	budget = vr->num;
	while (!READ_ONCE(q->stopped) && budget-- && q->seen != READ_ONCE(vr->avail->idx)) {
		unsigned head, n = 0, capacity = 0, op = vq->index;
		struct virtio_gpu_ctrl_hdr request = {};
		u64 resource = 0;
		int result;

		smp_rmb();
		head = READ_ONCE(vr->avail->ring[q->seen % vr->num]);
		if (kotux_chain(q, head, &n, &capacity, false) ||
		    (gpu && kotux_gpu_command(q, n, &op, &resource))) {
			kotux_complete(q, head, 0);
			continue;
		}
		if (gpu)
			memcpy(&request, q->scratch, sizeof(request));
		if (!q->token.id) {
			result = kotux_service_submit(gpu ? KOTUX_GPU : KOTUX_INPUT, op,
						       resource, q->scratch, n, capacity, &q->token);
			if (!result)
				schedule_delayed_work(&q->work, 1);
			if (result >= 0)
				return;
			// An older terminal client can resume without an input provider.
			if (!gpu)
				return;
		} else {
			n = capacity;
			result = kotux_service_collect(q->token, q->scratch, &n, 0);
			if (!result)
				return;
			q->token = (struct kotux_service_token){};
		}
		if (!gpu && !vq->index && (result < 0 || n != sizeof(struct virtio_input_event) ||
						!kotux_input_valid((void *)q->scratch))) {
			// Re-offer the same empty buffer on backend replacement.
			if (kotux_service_features() & KOTUX_INPUT)
				schedule_delayed_work(&q->work, 1);
			return;
		}
		if (gpu && !vq->index) {
			struct virtio_gpu_ctrl_hdr *resp = (void *)q->scratch;
			if (result < 0 || !kotux_response_valid(op, resp, n)) {
				memset(resp, 0, sizeof(*resp));
				resp->type = VIRTIO_GPU_RESP_ERR_UNSPEC;
				n = sizeof(*resp);
			}
			resp->flags = request.flags & VIRTIO_GPU_FLAG_FENCE;
			resp->fence_id = request.fence_id;
			resp->ctx_id = request.ctx_id;
		} else if (result < 0) {
			n = 0;
		}
		kotux_complete(q, head, n);
	}
}

static bool kotux_kick(struct virtqueue *vq)
{
	struct kotux_queue *q = &kotux_dev(vq->vdev)->queue[vq->index];
	unsigned long flags;
	spin_lock_irqsave(&kotux_lock, flags);
	if (vq == q->vq && !q->stopped)
		mod_delayed_work(system_wq, &q->work, 0);
	spin_unlock_irqrestore(&kotux_lock, flags);
	return true;
}

static void kotux_stop(struct kotux_queue *q)
{
	unsigned long flags;
	spin_lock_irqsave(&kotux_lock, flags);
	WRITE_ONCE(q->stopped, true);
	spin_unlock_irqrestore(&kotux_lock, flags);
	cancel_delayed_work_sync(&q->work);
	if (q->token.id)
		kotux_service_collect(q->token, NULL, NULL, 1);
	q->token = (struct kotux_service_token){};
}

static void kotux_delete(struct virtio_device *v)
{
	struct kotux_virtio_device *d = kotux_dev(v);
	int i;
	for (i = 0; i < 2; i++) {
		struct kotux_queue *q = d->queue + i;
		struct virtqueue *vq = READ_ONCE(q->vq);
		if (vq) {
			kotux_stop(q);
			spin_lock_irq(&kotux_lock);
			q->vq = NULL;
			spin_unlock_irq(&kotux_lock);
			vring_del_virtqueue(vq);
		}
		kfree(q->scratch);
		q->scratch = NULL;
	}
}

static int kotux_find(struct virtio_device *v, unsigned nvqs, struct virtqueue *vqs[],
		   struct virtqueue_info info[], struct irq_affinity *desc)
{
	struct kotux_virtio_device *d = kotux_dev(v);
	unsigned i;

	if (nvqs != 2)
		return -EINVAL;
	for (i = 0; i < nvqs; ++i) {
		struct kotux_queue *q = d->queue + i;
		q->seen = 0;
		q->token = (struct kotux_service_token){};
		q->scratch = kmalloc(KOTUX_SERVICE_BYTES, GFP_KERNEL);
		if (!q->scratch)
			goto fail;
		INIT_DELAYED_WORK(&q->work, kotux_run);
		vqs[i] = vring_create_virtqueue(i, KOTUX_VQ_SIZE, PAGE_SIZE, v, false, false,
						info[i].ctx, kotux_kick, info[i].callback, info[i].name);
		if (!vqs[i])
			goto fail;
		spin_lock_irq(&kotux_lock);
		q->vq = vqs[i];
		q->stopped = false;
		spin_unlock_irq(&kotux_lock);
	}
	return 0;
fail:
	kotux_delete(v);
	return -ENOMEM;
}

static u8 kotux_status(struct virtio_device *v) { return kotux_dev(v)->status; }
static void kotux_set_status(struct virtio_device *v, u8 status) { kotux_dev(v)->status = status; }
static void kotux_reset(struct virtio_device *v)
{
	unsigned i;
	kotux_dev(v)->status = 0;
	for (i = 0; i < 2; i++) {
		struct kotux_queue *q = &kotux_dev(v)->queue[i];
		if (!q->vq)
			continue;
		kotux_stop(q);
	}
	if (kotux_gpu(v))
		kotux_gpu_unbind();
}

static void kotux_get(struct virtio_device *v, unsigned off, void *buf, unsigned len)
{
	struct kotux_virtio_device *d = kotux_dev(v);
	unsigned size = kotux_gpu(v) ? sizeof(d->cfg.gpu) : sizeof(d->cfg.input);
	if (off > size || len > size - off)
		memset(buf, 0, len);
	else
		memcpy(buf, (u8 *)&d->cfg + off, len);
}
static void kotux_set(struct virtio_device *v, unsigned off, const void *buf, unsigned len)
{
	struct virtio_input_config *c = &kotux_dev(v)->cfg.input;
	unsigned i;
	if (kotux_gpu(v) || off > 1 || len != 1)
		return;
	*((u8 *)c + off) = *(const u8 *)buf;
	memset(&c->u, 0, sizeof(c->u));
	c->size = 0;
	switch (c->select) {
	case VIRTIO_INPUT_CFG_ID_NAME:
		c->size = strscpy(c->u.string, "Kotux virtio input", sizeof(c->u.string));
		break;
	case VIRTIO_INPUT_CFG_EV_BITS:
		switch (c->subsel) {
		case EV_KEY:
			for (i = 1; i <= KEY_COMPOSE; ++i)
				c->u.bitmap[i / 8] |= BIT(i % 8);
			c->u.bitmap[BTN_LEFT / 8] = 7;
			c->size = BTN_LEFT / 8 + 1;
			break;
		case EV_REL:
			c->u.bitmap[0] = BIT(REL_X) | BIT(REL_Y);
			c->u.bitmap[1] = BIT(REL_WHEEL - 8);
			c->size = 2;
			break;
		}
	}
}
static u64 kotux_features(struct virtio_device *v) { return BIT_ULL(VIRTIO_F_VERSION_1); }
static int kotux_finalize(struct virtio_device *v)
{
	vring_transport_features(v);
	return virtio_has_feature(v, VIRTIO_F_VERSION_1) ? 0 : -EINVAL;
}
static const struct virtio_config_ops kotux_config = {
	.get = kotux_get, .set = kotux_set, .get_status = kotux_status, .set_status = kotux_set_status,
	.reset = kotux_reset, .find_vqs = kotux_find, .del_vqs = kotux_delete,
	.get_features = kotux_features, .finalize_features = kotux_finalize,
};
static void kotux_release(struct device *dev)
{
	kfree(kotux_dev(container_of(dev, struct virtio_device, dev)));
}
static int kotux_register(int slot, unsigned type, const char *name)
{
	struct faux_device *parent = faux_device_create(name, NULL, NULL);
	struct kotux_virtio_device *d;
	int ret = -ENOMEM;
	if (!parent)
		return -ENODEV;
	parent->dev.dma_parms = devm_kzalloc(&parent->dev, sizeof(*parent->dev.dma_parms), GFP_KERNEL);
	if (!parent->dev.dma_parms)
		goto out;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		goto out;
	ret = dma_coerce_mask_and_coherent(&parent->dev, DMA_BIT_MASK(64));
	if (ret) {
		kfree(d);
		goto out;
	}
	d->dev.dev.parent = &parent->dev;
	d->dev.dev.release = kotux_release;
	d->dev.id.device = type;
	d->dev.id.vendor = 0x1af4;
	d->dev.config = &kotux_config;
	if (type == VIRTIO_ID_GPU)
		d->cfg.gpu.num_scanouts = 1;
	spin_lock_irq(&kotux_lock);
	kotux_devices[slot] = d;
	spin_unlock_irq(&kotux_lock);
	ret = register_virtio_device(&d->dev);
	if (!ret)
		return 0;
	spin_lock_irq(&kotux_lock);
	kotux_devices[slot] = NULL;
	spin_unlock_irq(&kotux_lock);
	put_device(&d->dev.dev);
out:
	faux_device_destroy(parent);
	return ret;
}

static DECLARE_WAIT_QUEUE_HEAD(kotux_wait);

// A generic, per-open asynchronous mailbox for optional guest packages.
// Failed/abandoned requests are never replayed into a different app.
struct kotux_file {
	struct mutex lock;
	struct kotux_service_token key;
};
static int kotux_open(struct inode *node, struct file *file)
{
	struct kotux_file *client;
	if (!(kotux_service_features() & KOTUX_MEDIA))
		return -ENODEV;
	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOMEM;
	mutex_init(&client->lock);
	file->private_data = client;
	return 0;
}
static int kotux_close(struct inode *node, struct file *file)
{
	struct kotux_file *client = file->private_data;
	if (client->key.id)
		kotux_service_collect(client->key, NULL, NULL, 1);
	kfree(client);
	return 0;
}
static ssize_t kotux_send(struct file *file, const char __user *buf, size_t n, loff_t *pos)
{
	struct kotux_file *client = file->private_data;
	struct kotux_guest_request req;
	void *data;
	int rc;
	if (n < sizeof(req) || n > sizeof(req) + KOTUX_SERVICE_BYTES)
		return -EMSGSIZE;
	if (copy_from_user(&req, buf, sizeof(req)))
		return -EFAULT;
	if (req.version != KOTUX_SERVICE_VERSION || req.reserved || !req.op ||
	    req.offset < sizeof(req) || req.offset > n || req.length > n - req.offset ||
	    req.capacity > KOTUX_SERVICE_BYTES)
		return -EINVAL;
	data = memdup_user(buf + req.offset, req.length);
	if (IS_ERR(data))
		return PTR_ERR(data);
	if (!mutex_trylock(&client->lock)) {
		kfree(data);
		return -EAGAIN;
	}
	rc = client->key.id ? 0 : kotux_service_submit(KOTUX_MEDIA, req.op, req.resource,
						       data, req.length, req.capacity, &client->key);
	mutex_unlock(&client->lock);
	kfree(data);
	return rc < 0 ? -ENODEV : rc ? (ssize_t)n : -EAGAIN;
}
static ssize_t kotux_receive(struct file *file, char __user *buf, size_t n, loff_t *pos)
{
	struct kotux_file *client = file->private_data;
	unsigned size = KOTUX_SERVICE_BYTES;
	int rc = -EAGAIN;
	void *data;
	if (mutex_lock_interruptible(&client->lock))
		return -ERESTARTSYS;
	if (!client->key.id)
		goto out;
	if (!kotux_service_ready(client->key)) {
		if (file->f_flags & O_NONBLOCK)
			goto out;
		rc = wait_event_interruptible(kotux_wait, kotux_service_ready(client->key));
		if (rc)
			goto out;
	}
	data = kmalloc(size, GFP_KERNEL);
	if (!data) {
		rc = -ENOMEM;
		goto out;
	}
	rc = kotux_service_collect(client->key, data, &size, 0);
	client->key = (struct kotux_service_token){};
	if (rc < 0)
		rc = -ECANCELED;
	else if (n < size)
		rc = -EMSGSIZE;
	else
		rc = copy_to_user(buf, data, size) ? -EFAULT : (int)size;
	kfree(data);
out:
	mutex_unlock(&client->lock);
	return rc;
}
static __poll_t kotux_poll(struct file *file, poll_table *wait)
{
	struct kotux_file *client = file->private_data;
	__poll_t ready = 0;
	poll_wait(file, &kotux_wait, wait);
	if (mutex_trylock(&client->lock)) {
		if (client->key.id && kotux_service_ready(client->key))
			ready = EPOLLIN | EPOLLRDNORM;
		mutex_unlock(&client->lock);
	}
	return ready;
}
static const struct file_operations kotux_ops = {
	.open = kotux_open, .release = kotux_close, .read = kotux_receive, .write = kotux_send, .poll = kotux_poll,
};
static struct miscdevice kotux_node = {
	.minor = MISC_DYNAMIC_MINOR, .name = "kotux-services", .fops = &kotux_ops, .mode = 0600,
};
static int __init kotux_init(void)
{
	unsigned mask = kotux_service_features();
	int rc;
	if ((mask & KOTUX_AUDIO) && (rc = kotux_audio_init()))
		return rc;
	if ((mask & KOTUX_MEDIA) && (rc = misc_register(&kotux_node)))
		return rc;
	if ((mask & KOTUX_INPUT) && (rc = kotux_register(0, VIRTIO_ID_INPUT, "kotux-input")))
		return rc;
	if (mask & KOTUX_GPU)
		return kotux_register(1, VIRTIO_ID_GPU, "kotux-gpu");
	return 0;
}
// The local terminal IRQ must be registered before the GPU probes.
late_initcall_sync(kotux_init);

// All callbacks run on guest CPUs. The existing IRQ 4 reaches the work
// queue even while a foreground application is idle in read or poll.
static void kotux_device_pump(void)
{
	unsigned i, j;
	unsigned long flags;
	wake_up_interruptible(&kotux_wait);
	kotux_audio_pump();
	spin_lock_irqsave(&kotux_lock, flags);
	for (i = 0; i < ARRAY_SIZE(kotux_devices); i++) {
		struct kotux_virtio_device *d = READ_ONCE(kotux_devices[i]);
		if (!d)
			continue;
		for (j = 0; j < 2; j++) {
			struct kotux_queue *q = &d->queue[j];
			if (READ_ONCE(q->vq) && !READ_ONCE(q->stopped))
				mod_delayed_work(system_wq, &q->work, 0);
		}
	}
	spin_unlock_irqrestore(&kotux_lock, flags);
}
static void kotux_device_rebind(void)
{
	// The new broker cannot recognize old tokens. Drive cancellation after
	// the saved CPU stacks have returned from the checkpoint rendezvous.
	trigger_irq(4);
}
