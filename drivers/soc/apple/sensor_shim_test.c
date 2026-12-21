// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* KUnit tests for the fingerprint sensor's system sleep. No hardware is touched. */

#include <kunit/test.h>
#include <kunit/test-bug.h>
#include <linux/kthread.h>

struct sep_fake_hw {
	/* 's' for a send, '0' and '1' for power writes, in order. */
	char calls[8];
	unsigned int ncalls;
	u8 sent[64];
	size_t sent_len;
	u8 first_sent[64];
	size_t first_sent_len;
	unsigned int send_count;
	int send_rc;
	int fail_send_at;
	int power_rc;
};

static struct sep_fake_hw *sep_fake(void)
{
	return kunit_get_current_test()->priv;
}

static void sep_fake_note(struct sep_fake_hw *f, char call)
{
	if (f->ncalls < ARRAY_SIZE(f->calls))
		f->calls[f->ncalls++] = call;
}

static int sep_fake_send(const void *tx, size_t len)
{
	struct sep_fake_hw *f = sep_fake();
	unsigned int idx = f->send_count++;

	sep_fake_note(f, 's');
	if (idx == 0) {
		f->first_sent_len = min(len, sizeof(f->first_sent));
		memcpy(f->first_sent, tx, f->first_sent_len);
	}
	f->sent_len = min(len, sizeof(f->sent));
	memcpy(f->sent, tx, f->sent_len);
	if (f->fail_send_at && (int)(idx + 1) == f->fail_send_at)
		return f->send_rc ?: -EIO;
	return f->send_rc;
}

static int sep_fake_set_power(int on)
{
	struct sep_fake_hw *f = sep_fake();

	sep_fake_note(f, on ? '1' : '0');
	return f->power_rc;
}

static const struct sep_sensor_hw sep_fake_hw = {
	.set_power = sep_fake_set_power,
	.send = sep_fake_send,
};

static int sep_sensor_test_init(struct kunit *test)
{
	test->priv = kunit_kzalloc(test, sizeof(struct sep_fake_hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, test->priv);
	return 0;
}

static void sep_sensor_sleep_sends_the_command_then_cuts_power(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = { .powered = true };

	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_locked(&sensor, &sep_fake_hw), 0);
	KUNIT_ASSERT_EQ(test, f->ncalls, 2U);
	KUNIT_EXPECT_MEMEQ(test, f->calls, "s0", 2);
	KUNIT_EXPECT_EQ(test, f->sent_len, sizeof(sep_sensor_cmd_sleep));
	KUNIT_EXPECT_MEMEQ(test, f->sent, sep_sensor_cmd_sleep, sizeof(sep_sensor_cmd_sleep));
	KUNIT_EXPECT_FALSE(test, sensor.powered);
	KUNIT_EXPECT_TRUE(test, sensor.asleep);
}

static void sep_sensor_sleep_leaves_an_unpowered_sensor_alone(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = { .powered = false };

	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_locked(&sensor, &sep_fake_hw), 0);
	KUNIT_EXPECT_EQ(test, f->ncalls, 0U);
	KUNIT_EXPECT_FALSE(test, sensor.powered);
	KUNIT_EXPECT_TRUE(test, sensor.asleep);
}

static void sep_sensor_sleep_cuts_power_when_the_command_fails(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = { .powered = true };

	f->send_rc = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_locked(&sensor, &sep_fake_hw), 0);
	KUNIT_ASSERT_EQ(test, f->ncalls, 2U);
	KUNIT_EXPECT_MEMEQ(test, f->calls, "s0", 2);
	KUNIT_EXPECT_FALSE(test, sensor.powered);
}

static void sep_sensor_sleep_counts_a_failed_power_off_as_on(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = { .powered = true };

	f->power_rc = -EIO;
	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_locked(&sensor, &sep_fake_hw), -EIO);
	KUNIT_EXPECT_TRUE(test, sensor.powered);
	KUNIT_EXPECT_TRUE(test, sensor.asleep);
}

static void sep_sensor_requests_wait_for_the_resume(struct kunit *test)
{
	struct sep_sensor_lifetime sensor = { .powered = true };
	struct device *dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dev);
	KUNIT_EXPECT_EQ(test, sep_sensor_awake_locked(&sensor), 0);
	sep_sensor_sleep_locked(&sensor, &sep_fake_hw);
	KUNIT_EXPECT_EQ(test, sep_sensor_awake_locked(&sensor), -ESHUTDOWN);

	dev_set_drvdata(dev, &sensor);
	KUNIT_EXPECT_EQ(test, sep_sensor_resume(dev), 0);
	KUNIT_EXPECT_EQ(test, sep_sensor_awake_locked(&sensor), 0);
	/* The resume powers nothing: the next bring-up does. */
	KUNIT_EXPECT_FALSE(test, sensor.powered);
	KUNIT_EXPECT_EQ(test, ((struct sep_fake_hw *)test->priv)->ncalls, 2U);
}

static void sep_sensor_power_writes_are_tracked(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = {};

	KUNIT_EXPECT_EQ(test, sep_sensor_write_power(&sensor, &sep_fake_hw, 1), 0);
	KUNIT_EXPECT_TRUE(test, sensor.powered);
	KUNIT_EXPECT_EQ(test, sep_sensor_write_power(&sensor, &sep_fake_hw, 0), 0);
	KUNIT_EXPECT_FALSE(test, sensor.powered);

	f->power_rc = -EIO;
	KUNIT_EXPECT_EQ(test, sep_sensor_write_power(&sensor, &sep_fake_hw, 1), -EIO);
	KUNIT_EXPECT_TRUE(test, sensor.powered);
	sensor.powered = false;
	KUNIT_EXPECT_EQ(test, sep_sensor_write_power(&sensor, &sep_fake_hw, 0), -EIO);
	KUNIT_EXPECT_TRUE(test, sensor.powered);
}

/* Framed like the driver's other commands: 0x80, opcode, then the length at 3. */
static void sep_sensor_sleep_command_is_framed(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, sizeof(sep_sensor_cmd_sleep), (size_t)7);
	KUNIT_EXPECT_EQ(test, sep_sensor_cmd_sleep[0], (u8)0x80);
	KUNIT_EXPECT_EQ(test, sep_sensor_cmd_sleep[1], (u8)0x31);
	KUNIT_EXPECT_EQ(test, (size_t)get_unaligned_le16(&sep_sensor_cmd_sleep[3]),
			sizeof(sep_sensor_cmd_sleep));
}

struct sep_sensor_test_remove {
	struct spi_device *spi;
	struct completion started;
	struct completion done;
};

static int sep_sensor_test_remove_fn(void *data)
{
	struct sep_sensor_test_remove *rm = data;

	complete(&rm->started);
	sep_sensor_remove(rm->spi);
	complete(&rm->done);
	return 0;
}

static struct sep_sensor_lifetime *
sep_sensor_test_bind_fake(struct kunit *test, struct spi_device *spi)
{
	struct sep_sensor_lifetime *sensor, *prev;

	sensor = kzalloc_obj(*sensor);
	KUNIT_ASSERT_NOT_NULL(test, sensor);
	mutex_init(&sensor->lock);
	refcount_set(&sensor->refs, 1);

	mutex_lock(&sep_sensor_registry_lock);
	prev = sep_active_sensor;
	if (!prev) {
		spi_set_drvdata(spi, sensor);
		sep_active_sensor = sensor;
	}
	mutex_unlock(&sep_sensor_registry_lock);
	if (prev) {
		sep_sensor_put(sensor);
		KUNIT_ASSERT_NULL(test, prev);
	}
	return sensor;
}

/*
 * Holding sensor->lock across a concurrent sep_sensor_remove() must keep
 * @sensor alive even after remove finishes and drops the binding reference,
 * so the caller's mutex_unlock() slowpath never touches freed slab memory.
 */
static void sep_sensor_remove_keeps_lifetime_until_unlock(struct kunit *test)
{
	struct spi_device *spi = kunit_kzalloc(test, sizeof(*spi), GFP_KERNEL);
	struct sep_sensor_lifetime *sensor, *locked;
	struct sep_sensor_test_remove rm;
	struct task_struct *task;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	sensor = sep_sensor_test_bind_fake(test, spi);

	locked = sep_lock_sensor();
	KUNIT_ASSERT_PTR_EQ(test, locked, sensor);
	KUNIT_EXPECT_EQ(test, refcount_read(&sensor->refs), 2U);

	rm.spi = spi;
	init_completion(&rm.started);
	init_completion(&rm.done);
	task = kthread_run(sep_sensor_test_remove_fn, &rm, "sep-sensor-rm");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&rm.started, 2 * HZ));

	/* Remove must block on sensor->lock while the caller holds it. */
	KUNIT_EXPECT_FALSE(test, wait_for_completion_timeout(&rm.done, HZ / 20));

	/*
	 * Split mutex_unlock() and sep_sensor_put() to deterministically cover
	 * the worst-case interleaving where remove returns and drops its ref
	 * before the unlocking caller finishes.
	 */
	mutex_unlock(&sensor->lock);
	KUNIT_ASSERT_TRUE(test, wait_for_completion_timeout(&rm.done, 2 * HZ));

	KUNIT_EXPECT_NULL(test, spi_get_drvdata(spi));
	KUNIT_EXPECT_NULL(test, sep_lock_sensor());
	KUNIT_EXPECT_EQ(test, refcount_read(&sensor->refs), 1U);

	sep_sensor_put(sensor);
}

/*
 * Repeated concurrent sep_unlock_sensor() vs sep_sensor_remove() stress to
 * catch mutex slowpath slab UAFs under slub_debug=FPZ and DEBUG_MUTEXES.
 */
static void sep_sensor_unlock_remove_race_stress(struct kunit *test)
{
	struct spi_device *spi = kunit_kzalloc(test, sizeof(*spi), GFP_KERNEL);
	struct sep_sensor_test_remove rm;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, spi);
	for (i = 0; i < 64; i++) {
		struct sep_sensor_lifetime *sensor, *locked;
		struct task_struct *task;

		sensor = sep_sensor_test_bind_fake(test, spi);
		locked = sep_lock_sensor();
		KUNIT_ASSERT_PTR_EQ(test, locked, sensor);

		rm.spi = spi;
		init_completion(&rm.started);
		init_completion(&rm.done);
		task = kthread_run(sep_sensor_test_remove_fn, &rm,
				   "sep-sensor-race");
		KUNIT_ASSERT_FALSE(test, IS_ERR(task));
		KUNIT_ASSERT_TRUE(test,
				  wait_for_completion_timeout(&rm.started, 2 * HZ));
		/* Give remove time to queue as a contended waiter on sensor->lock. */
		usleep_range(50, 150);

		sep_unlock_sensor(sensor);
		KUNIT_ASSERT_TRUE(test,
				  wait_for_completion_timeout(&rm.done, 2 * HZ));
		KUNIT_EXPECT_NULL(test, spi_get_drvdata(spi));
		KUNIT_EXPECT_NULL(test, sep_lock_sensor());
	}
}

/* A rejected probe (-EBUSY) must free its own lifetime without disturbing active. */
static void sep_sensor_probe_busy_drops_rejected_lifetime(struct kunit *test)
{
	struct spi_device *active_spi = kunit_kzalloc(test, sizeof(*active_spi), GFP_KERNEL);
	struct spi_device *other_spi = kunit_kzalloc(test, sizeof(*other_spi), GFP_KERNEL);
	struct sep_sensor_lifetime *sensor;

	KUNIT_ASSERT_NOT_NULL(test, active_spi);
	KUNIT_ASSERT_NOT_NULL(test, other_spi);
	sensor = sep_sensor_test_bind_fake(test, active_spi);

	KUNIT_EXPECT_EQ(test, sep_sensor_probe(other_spi), -EBUSY);
	KUNIT_EXPECT_NULL(test, spi_get_drvdata(other_spi));
	KUNIT_EXPECT_PTR_EQ(test, spi_get_drvdata(active_spi), sensor);
	KUNIT_EXPECT_EQ(test, refcount_read(&sensor->refs), 1U);

	sep_sensor_remove(active_spi);
	KUNIT_EXPECT_NULL(test, spi_get_drvdata(active_spi));
	KUNIT_EXPECT_NULL(test, sep_lock_sensor());
}

/* Opt-in wake_on_touch arms the sensor across sleep and handles wake. */
static void sep_sensor_wake_on_touch_arms_on_sleep_and_captures_on_wake(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = { .powered = true };
	struct device *dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dev);
	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_policy_locked(&sensor, &sep_fake_hw, true), 0);
	KUNIT_ASSERT_EQ(test, f->ncalls, 2U);
	KUNIT_EXPECT_MEMEQ(test, f->calls, "ss", 2);
	KUNIT_EXPECT_EQ(test, f->first_sent_len, (size_t)SEP_WAKE_CONFIG_FRAME_LEN);
	KUNIT_EXPECT_EQ(test, f->first_sent[0], (u8)0x80);
	KUNIT_EXPECT_EQ(test, f->first_sent[1], (u8)0x43);
	KUNIT_EXPECT_EQ(test, get_unaligned_be16(&f->first_sent[2]),
			(u16)SEP_WAKE_CONFIG_FRAME_LEN);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(&f->first_sent[7]),
			SEP_WAKE_CONFIG_MAGIC);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(&f->first_sent[11]),
			(u16)SEP_WAKE_CONFIG_PAYLOAD_LEN);
	KUNIT_EXPECT_EQ(test, f->sent_len, sizeof(sep_sensor_cmd_arm_fdet));
	KUNIT_EXPECT_MEMEQ(test, f->sent, sep_sensor_cmd_arm_fdet,
			   sizeof(sep_sensor_cmd_arm_fdet));
	KUNIT_EXPECT_TRUE(test, sensor.powered);
	KUNIT_EXPECT_TRUE(test, sensor.asleep);
	KUNIT_EXPECT_TRUE(test, sensor.wake_armed);

	dev_set_drvdata(dev, &sensor);
	KUNIT_EXPECT_EQ(test, sep_sensor_resume(dev), 0);
	KUNIT_EXPECT_FALSE(test, sensor.asleep);
	KUNIT_EXPECT_FALSE(test, sensor.wake_armed);
	KUNIT_EXPECT_TRUE(test, sensor.wake_pending);

	/* Wake with finger present triggers wake capture. */
	KUNIT_EXPECT_EQ(test, sep_sensor_wake_disarm_locked(&sensor, &sep_fake_hw, true), 1);
	KUNIT_EXPECT_FALSE(test, sensor.wake_pending);
	KUNIT_EXPECT_EQ(test, f->sent_len, sizeof(sep_sensor_cmd_wake_capture));
	KUNIT_EXPECT_MEMEQ(test, f->sent, sep_sensor_cmd_wake_capture,
			   sizeof(sep_sensor_cmd_wake_capture));
}

static void sep_sensor_wake_on_touch_disarms_idle_and_falls_back_on_error(struct kunit *test)
{
	struct sep_fake_hw *f = test->priv;
	struct sep_sensor_lifetime sensor = { .powered = true };
	struct device *dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dev);
	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_policy_locked(&sensor, &sep_fake_hw, true), 0);
	dev_set_drvdata(dev, &sensor);
	KUNIT_EXPECT_EQ(test, sep_sensor_resume(dev), 0);
	/* Wake with no finger disarms cleanly with CMD_IDLE (0x30). */
	KUNIT_EXPECT_EQ(test, sep_sensor_wake_disarm_locked(&sensor, &sep_fake_hw, false), 0);
	KUNIT_EXPECT_EQ(test, f->sent_len, sizeof(sep_sensor_cmd_idle));
	KUNIT_EXPECT_MEMEQ(test, f->sent, sep_sensor_cmd_idle, sizeof(sep_sensor_cmd_idle));

	/* SPI failure while arming falls back safely to sleep and power-off. */
	memset(f, 0, sizeof(*f));
	f->fail_send_at = 2;
	KUNIT_EXPECT_EQ(test, sep_sensor_sleep_policy_locked(&sensor, &sep_fake_hw, true), 0);
	KUNIT_EXPECT_FALSE(test, sensor.wake_armed);
	KUNIT_EXPECT_FALSE(test, sensor.powered);
	KUNIT_EXPECT_EQ(test, f->ncalls, 4U);
	KUNIT_EXPECT_MEMEQ(test, f->calls, "sss0", 4);
}

static struct kunit_case sep_sensor_sleep_cases[] = {
	KUNIT_CASE(sep_sensor_sleep_sends_the_command_then_cuts_power),
	KUNIT_CASE(sep_sensor_sleep_leaves_an_unpowered_sensor_alone),
	KUNIT_CASE(sep_sensor_sleep_cuts_power_when_the_command_fails),
	KUNIT_CASE(sep_sensor_sleep_counts_a_failed_power_off_as_on),
	KUNIT_CASE(sep_sensor_requests_wait_for_the_resume),
	KUNIT_CASE(sep_sensor_power_writes_are_tracked),
	KUNIT_CASE(sep_sensor_sleep_command_is_framed),
	KUNIT_CASE(sep_sensor_remove_keeps_lifetime_until_unlock),
	KUNIT_CASE(sep_sensor_unlock_remove_race_stress),
	KUNIT_CASE(sep_sensor_probe_busy_drops_rejected_lifetime),
	KUNIT_CASE(sep_sensor_wake_on_touch_arms_on_sleep_and_captures_on_wake),
	KUNIT_CASE(sep_sensor_wake_on_touch_disarms_idle_and_falls_back_on_error),
	{}
};

static struct kunit_suite sep_sensor_sleep_suite = {
	.name = "apple_sep_sensor_sleep",
	.init = sep_sensor_test_init,
	.test_cases = sep_sensor_sleep_cases,
};

kunit_test_suite(sep_sensor_sleep_suite);
