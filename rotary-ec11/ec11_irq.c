#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/input.h>
#include <linux/kfifo.h>
#include <linux/workqueue.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/log2.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/string.h>



enum { BH_TASKLET = 0, BH_WORKQUEUE =1 , BH_THREADED =2};


static int bh_mode = BH_THREADED;
module_param(bh_mode, int, 0444);
MODULE_PARM_DESC(bh_mode, "0=tasklet 1=workqueue 2=threaded irq");

static unsigned int debounce_us;
module_param(debounce_us, uint, 0444);
MODULE_PARM_DESC(debounce_us, "0=pure irq; >0 = hrtimer debounce window (us)");

static bool try_sleep;
module_param(try_sleep, bool, 0644);
MODULE_PARM_DESC(try_sleep, "experiment: call might_sleep()/usleep in bottom half");

static bool use_highpri_wq = true;
module_param(use_highpri_wq, bool, 0444);
MODULE_PARM_DESC(use_highpri_wq, "workqueue mode: system_highpri_wq(1) or system_wq(0)");

#define EC11_FIFO_SZ	64		/* 必须是 2 的幂 */
#define HIST_BUCKETS	16		/* 按 log2(us) 分桶 */
#define FAST_REV_NS	(50ULL * NSEC_PER_MSEC)

struct ec11_sample {
	u64 ts;		/* 上半部时间戳，ktime_get_ns()，CLOCK_MONOTONIC */
	u8 ab;		/* bit1 = A, bit0 = B（逻辑电平） */
};

struct ec11 {
	struct device *dev;
	struct input_dev *input;
	struct gpio_desc *gpio_a, *gpio_b, *gpio_dbg;
	int irq_a, irq_b;

	DECLARE_KFIFO(fifo, struct ec11_sample, EC11_FIFO_SZ);
	spinlock_t fifo_lock;

	struct tasklet_struct tasklet;
	struct work_struct work;
	struct mutex dec_lock;		/* threaded 模式下 A/B 两个线程可能并发 */
	struct hrtimer timer;
	u8 stable_ab;			/* 只在 hrtimer 回调里读写 */

	/* 解码器状态：只在（串行化的）下半部里访问 */
	u8 last_ab;
	int accum;
	u32 steps_per_detent;		/* 4 = 一个格雷码周期一格（常见 EC11） */
	int last_dir;
	u64 last_report_ns;
	bool dbg_level;

	/* 统计 */
	atomic64_t irq_cnt;
	u64 reports, invalid_cnt, fifo_overflow, fast_rev;
	u64 lat_min_ns, lat_max_ns, lat_sum_ns;
	u32 lat_hist[HIST_BUCKETS];

	/* 最近一次下半部的执行上下文快照 */
	char ctx_comm[TASK_COMM_LEN];
	int ctx_pid, ctx_cpu, ctx_in_task, ctx_in_softirq, ctx_in_hardirq;
	unsigned int ctx_preempt;

	struct dentry *dbgdir;
};

/*
 * 索引 = (prev_ab << 2) | cur_ab
 * +1 = 顺时针一个过渡，-1 = 逆时针，0 = 无变化，2 = 非法（A、B 同时变化）
 * 顺时针：00 -> 10 -> 11 -> 01 -> 00
 */
static const s8 qdec_table[16] = {
	 0, -1, +1,  2,		/* 00 -> 00 01 10 11 */
	+1,  0,  2, -1,		/* 01 -> 00 01 10 11 */
	-1,  2,  0, +1,		/* 10 -> 00 01 10 11 */
	 2, +1, -1,  0,		/* 11 -> 00 01 10 11 */
};

static inline u8 ec11_read_ab(struct ec11 *ec)
{
	/* RK3566 GPIO 是 MMIO，不会睡眠，可在硬中断里调用 */
	return (gpiod_get_value(ec->gpio_a) << 1) | gpiod_get_value(ec->gpio_b);
}

static void ec11_snap_ctx(struct ec11 *ec)
{
	strscpy(ec->ctx_comm, current->comm, sizeof(ec->ctx_comm));
	ec->ctx_pid = current->pid;
	ec->ctx_cpu = raw_smp_processor_id();
	ec->ctx_in_task = in_task();
	ec->ctx_in_softirq = !!in_softirq();
	ec->ctx_in_hardirq = !!in_hardirq();
	ec->ctx_preempt = preempt_count();
}

static bool ec11_is_detent(struct ec11 *ec, u8 ab)
{
	if (ec->steps_per_detent == 2)
		return ab == 0 || ab == 3;	/* 半周期一格：00 和 11 都是定位点 */
	return ab == 0;				/* 全周期一格：只有 00 是定位点 */
}

static void ec11_report(struct ec11 *ec, int dir, u64 sample_ts)
{
	u64 now = ktime_get_ns();
	u64 lat = now - sample_ts;
	u32 us = div_u64(lat, NSEC_PER_USEC);
	int b = us ? min_t(int, ilog2(us) + 1, HIST_BUCKETS - 1) : 0;

	input_report_rel(ec->input, REL_X, dir);
	input_sync(ec->input);

	if (ec->gpio_dbg) {			/* 给逻辑分析仪看的翻转脚 */
		ec->dbg_level = !ec->dbg_level;
		gpiod_set_value(ec->gpio_dbg, ec->dbg_level);
	}
	trace_printk("ec11_report dir=%d sample_ts=%llu lat_ns=%llu\n",
		     dir, sample_ts, lat);

	ec->reports++;
	ec->lat_hist[b]++;
	ec->lat_sum_ns += lat;
	if (!ec->lat_min_ns || lat < ec->lat_min_ns)
		ec->lat_min_ns = lat;
	if (lat > ec->lat_max_ns)
		ec->lat_max_ns = lat;

	if (ec->last_dir && dir != ec->last_dir &&
	    now - ec->last_report_ns < FAST_REV_NS)
		ec->fast_rev++;			/* 50ms 内反向：大概率是误触发 */
	ec->last_dir = dir;
	ec->last_report_ns = now;
}

static void ec11_process(struct ec11 *ec, const struct ec11_sample *s)
{
	s8 d = qdec_table[(ec->last_ab << 2) | s->ab];
	int thr = ec->steps_per_detent / 2;	/* 容忍丢一个过渡 */

	ec->last_ab = s->ab;
	if (d == 2) {				/* 非法跳变：丢过渡或抖动 */
		ec->invalid_cnt++;
		ec->accum = 0;
		return;
	}
	if (!d)
		return;
	ec->accum += d;
	if (ec11_is_detent(ec, s->ab)) {
		if (ec->accum >= thr)
			ec11_report(ec, +1, s->ts);
		else if (ec->accum <= -thr)
			ec11_report(ec, -1, s->ts);
		ec->accum = 0;
	}
}

static void ec11_drain(struct ec11 *ec)
{
	struct ec11_sample s;

	ec11_snap_ctx(ec);
	if (try_sleep) {
		might_sleep();			/* 原子上下文里会打印 BUG 警告 */
		if (in_task())
			usleep_range(200, 400);
	}
	while (kfifo_out_spinlocked(&ec->fifo, &s, 1, &ec->fifo_lock))
		ec11_process(ec, &s);
}

/* ---------------- 三种下半部 ---------------- */
static void ec11_tasklet_fn(struct tasklet_struct *t)
{
	struct ec11 *ec = from_tasklet(ec, t, tasklet);

	ec11_drain(ec);		/* 同一 tasklet 不会在多个 CPU 并发，无需加锁 */
}

static void ec11_work_fn(struct work_struct *w)
{
	struct ec11 *ec = container_of(w, struct ec11, work);

	mutex_lock(&ec->dec_lock);	/* 进程上下文，可以用 mutex */
	ec11_drain(ec);
	mutex_unlock(&ec->dec_lock);
}

static irqreturn_t ec11_thread_fn(int irq, void *dev_id)
{
	struct ec11 *ec = dev_id;

	mutex_lock(&ec->dec_lock);	/* irq/N-ec11-a 与 irq/M-ec11-b 可能并发 */
	ec11_drain(ec);
	mutex_unlock(&ec->dec_lock);
	return IRQ_HANDLED;
}

/* 从硬中断或 hrtimer 回调里触发下半部 */
static irqreturn_t ec11_kick_bh(struct ec11 *ec, bool from_timer)
{
	switch (bh_mode) {
	case BH_TASKLET:
		tasklet_schedule(&ec->tasklet);
		return IRQ_HANDLED;
	case BH_WORKQUEUE:
		queue_work(use_highpri_wq ? system_highpri_wq : system_wq,
			   &ec->work);
		return IRQ_HANDLED;
	default:
		if (from_timer) {
			irq_wake_thread(ec->irq_a, ec);
			return IRQ_HANDLED;
		}
		return IRQ_WAKE_THREAD;
	}
}

/* ---------------- 上半部 ---------------- */
static irqreturn_t ec11_hardirq(int irq, void *dev_id)
{
	struct ec11 *ec = dev_id;
	struct ec11_sample s;

	atomic64_inc(&ec->irq_cnt);

	if (debounce_us) {
		/* 每个边沿都把定时器往后推：信号稳定 debounce_us 后才采样 */
		hrtimer_start(&ec->timer, ns_to_ktime(debounce_us * 1000ULL),
			      HRTIMER_MODE_REL);
		return IRQ_HANDLED;
	}

	s.ts = ktime_get_ns();
	s.ab = ec11_read_ab(ec);
	if (!kfifo_in_spinlocked(&ec->fifo, &s, 1, &ec->fifo_lock))
		ec->fifo_overflow++;
	return ec11_kick_bh(ec, false);
}

static enum hrtimer_restart ec11_timer_fn(struct hrtimer *t)
{
	struct ec11 *ec = container_of(t, struct ec11, timer);
	struct ec11_sample s;

	s.ts = ktime_get_ns();
	s.ab = ec11_read_ab(ec);
	if (s.ab == ec->stable_ab)
		return HRTIMER_NORESTART;	/* 抖了一下又回去了：丢弃 */
	ec->stable_ab = s.ab;
	if (!kfifo_in_spinlocked(&ec->fifo, &s, 1, &ec->fifo_lock))
		ec->fifo_overflow++;
	ec11_kick_bh(ec, true);
	return HRTIMER_NORESTART;
}

/* ---------------- debugfs ---------------- */
static int ec11_stats_show(struct seq_file *m, void *v)
{
	static const char * const names[] = { "tasklet", "workqueue", "threaded" };
	struct ec11 *ec = m->private;
	u64 avg = ec->reports ? div64_u64(ec->lat_sum_ns, ec->reports) : 0;
	int i;

	seq_printf(m, "bh_mode=%s debounce_us=%u steps_per_detent=%u\n",
		   names[clamp(bh_mode, 0, 2)], debounce_us, ec->steps_per_detent);
	seq_printf(m, "irq=%lld reports=%llu invalid=%llu fast_reversal=%llu fifo_overflow=%llu\n",
		   atomic64_read(&ec->irq_cnt), ec->reports, ec->invalid_cnt,
		   ec->fast_rev, ec->fifo_overflow);
	seq_printf(m, "bh ctx: comm=%s pid=%d cpu=%d in_task=%d in_softirq=%d in_hardirq=%d preempt_count=0x%x\n",
		   ec->ctx_comm, ec->ctx_pid, ec->ctx_cpu, ec->ctx_in_task,
		   ec->ctx_in_softirq, ec->ctx_in_hardirq, ec->ctx_preempt);
	seq_printf(m, "latency(top-half ts -> input_report) min=%llu avg=%llu max=%llu ns\n",
		   ec->lat_min_ns, avg, ec->lat_max_ns);
	for (i = 0; i < HIST_BUCKETS; i++) {
		u32 lo = i ? 1U << (i - 1) : 0, hi = 1U << i;

		if (ec->lat_hist[i])
			seq_printf(m, "  [%6u, %6u) us : %u\n", lo, hi, ec->lat_hist[i]);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ec11_stats);

static int ec11_reset_set(void *data, u64 val)
{
	struct ec11 *ec = data;

	atomic64_set(&ec->irq_cnt, 0);
	ec->reports = ec->invalid_cnt = ec->fifo_overflow = ec->fast_rev = 0;
	ec->lat_min_ns = ec->lat_max_ns = ec->lat_sum_ns = 0;
	memset(ec->lat_hist, 0, sizeof(ec->lat_hist));
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(ec11_reset_fops, NULL, ec11_reset_set, "%llu\n");

/* ---------------- probe / remove ---------------- */
static int ec11_req_irq(struct ec11 *ec, int irq, const char *name)
{
	unsigned long flags = IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING;

	if (bh_mode == BH_THREADED)
		return devm_request_threaded_irq(ec->dev, irq, ec11_hardirq,
						 ec11_thread_fn,
						 flags | IRQF_ONESHOT, name, ec);
	return devm_request_irq(ec->dev, irq, ec11_hardirq, flags, name, ec);
}

static int ec11_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ec11 *ec;
	int ret;

	ec = devm_kzalloc(dev, sizeof(*ec), GFP_KERNEL); 
	if (!ec)
		return -ENOMEM;
	ec->dev = dev;

	ec->gpio_a = devm_gpiod_get(dev, "a", GPIOD_IN);	/* a-gpios */
	if (IS_ERR(ec->gpio_a))
		return dev_err_probe(dev, PTR_ERR(ec->gpio_a), "get a-gpios\n");
	ec->gpio_b = devm_gpiod_get(dev, "b", GPIOD_IN);	/* b-gpios */
	if (IS_ERR(ec->gpio_b))
		return dev_err_probe(dev, PTR_ERR(ec->gpio_b), "get b-gpios\n");
	ec->gpio_dbg = devm_gpiod_get_optional(dev, "debug", GPIOD_OUT_LOW);
	if (IS_ERR(ec->gpio_dbg))
		return dev_err_probe(dev, PTR_ERR(ec->gpio_dbg), "get debug-gpios\n");

	if (gpiod_cansleep(ec->gpio_a) || gpiod_cansleep(ec->gpio_b))
		return dev_err_probe(dev, -EINVAL, "gpio may sleep, cannot read in hardirq\n");

	ec->steps_per_detent = 4;
	device_property_read_u32(dev, "ec11,steps-per-detent", &ec->steps_per_detent);
	if (ec->steps_per_detent != 2 && ec->steps_per_detent != 4)
		return dev_err_probe(dev, -EINVAL, "steps-per-detent must be 2 or 4\n");

	INIT_KFIFO(ec->fifo);
	spin_lock_init(&ec->fifo_lock);
	mutex_init(&ec->dec_lock);
	tasklet_setup(&ec->tasklet, ec11_tasklet_fn);
	INIT_WORK(&ec->work, ec11_work_fn);
	hrtimer_init(&ec->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	ec->timer.function = ec11_timer_fn;
	ec->last_ab = ec->stable_ab = ec11_read_ab(ec);

	ec->input = devm_input_allocate_device(dev);
	if (!ec->input)
		return -ENOMEM;
	ec->input->name = "ec11-irq";
	ec->input->phys = "ec11-irq/input0";
	ec->input->id.bustype = BUS_HOST;
	input_set_capability(ec->input, EV_REL, REL_X);
	ret = input_register_device(ec->input);	/* 先注册 input，再开中断 */
	if (ret)
		return ret;

	ec->irq_a = gpiod_to_irq(ec->gpio_a);
	ec->irq_b = gpiod_to_irq(ec->gpio_b);
	if (ec->irq_a < 0 || ec->irq_b < 0)
		return dev_err_probe(dev, -EINVAL, "gpiod_to_irq failed\n");
	ret = ec11_req_irq(ec, ec->irq_a, "ec11-a");
	if (ret)
		return dev_err_probe(dev, ret, "request irq a\n");
	ret = ec11_req_irq(ec, ec->irq_b, "ec11-b");
	if (ret)
		return dev_err_probe(dev, ret, "request irq b\n");

	ec->dbgdir = debugfs_create_dir("ec11_irq", NULL);
	debugfs_create_file("stats", 0444, ec->dbgdir, ec, &ec11_stats_fops);
	debugfs_create_file_unsafe("reset", 0200, ec->dbgdir, ec, &ec11_reset_fops);

	platform_set_drvdata(pdev, ec);
	dev_info(dev, "irq a=%d b=%d bh_mode=%d debounce_us=%u steps_per_detent=%u\n",
		 ec->irq_a, ec->irq_b, bh_mode, debounce_us, ec->steps_per_detent);
	return 0;
}

static int ec11_remove(struct platform_device *pdev)
{
	struct ec11 *ec = platform_get_drvdata(pdev);

	/* devm 会在 remove 之后才 free_irq，所以这里先手动关中断、停下半部 */
	disable_irq(ec->irq_a);
	disable_irq(ec->irq_b);
	hrtimer_cancel(&ec->timer);
	tasklet_kill(&ec->tasklet);
	cancel_work_sync(&ec->work);
	debugfs_remove_recursive(ec->dbgdir);
	return 0;
}

/* Match the platform device after the module is loaded manually. */
static const struct of_device_id ec11_of_match[] = {
	{ .compatible = "tspi,ec11-irq" },
	{ }
};

static struct platform_driver ec11_driver = {
	.probe		= ec11_probe,
	.remove		= ec11_remove,
    .driver		= {
		.name	= "ec11_irq",
		.of_match_table = of_match_ptr(ec11_of_match),
	}
};
module_platform_driver(ec11_driver);
MODULE_DESCRIPTION("EC11 rotary encoder: top/bottom half study driver");
MODULE_AUTHOR("xiaohui dmz2238099889@gmail.com");
MODULE_LICENSE("GPL v2");
