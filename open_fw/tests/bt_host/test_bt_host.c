/* Bluedroid end-to-end host harness, path (b) "through M1" (plan docs/BLUETOOTH_BLUEDROID_PLAN.md M3, step 5):
 * real Bluedroid (patches 0001-0023) + bt_port (alarms, esp_timer shim, store, entropy) + bt_ctrl + tests/fake_rom.c,
 * on FreeRTOS-Kernel V11.1.0 (POSIX port), under ASan/UBSan (TSan variant: make test-bt-host-tsan).
 *
 *   test_bt_host [all [N]]       all scenarios: patch 0009 fixed_queue slot restore, init+enable, GAP name/scan mode,
 *                                disable+deinit, patch 0010 NOACK at zero command credits, N-cycle leak loop (default 200)
 *   test_bt_host fixedq          the patch 0009 scenario alone
 *   test_bt_host noack           the patch 0010 scenario alone
 *   test_bt_host cycles N        the leak loop with N cycles
 *   test_bt_host phone IMG       phone mode end to end (tests/bt_host/test_phone.c): the BT=1 XREC backend over this
 *                                stack and the fake ROM's scripted laptop; IMG = a 4096-sector exFAT image (SD card)
 *   test_bt_host_hp hp           headphones-path smoke (tests/bt_host/test_hp_link.c): inquiry, names, cancel, page,
 *                                disconnect, with bt_ctrl's BT_CTRL_HP_GATE_LIST rows forwarded
 *   test_bt_host sweep-count [M] prints "SWEEP_ALLOCS <M> <n>": allocation attempts made while the call under test
 *                                runs; M = init | enable (default) | disable | deinit (esp_bluedroid_<M>())
 *   test_bt_host sweep-one N [M] one cycle with the N-th allocation attempt of that call failing; exit 0 when the call
 *                                completed (OK) or failed cleanly (CLEAN_FAIL), the stack tore down with no leak and a
 *                                following clean cycle (init, enable, disable, deinit) still works; a point whose N-th
 *                                attempt never happened (nothing injected) fails
 *
 * Every blocking step runs under a deadline enforced by a watchdog pthread outside FreeRTOS (exit code 124 + the
 * step name on expiry), so a hang never stalls the gate.
 * SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "FreeRTOS.h"
#include "task.h"
#include "openfw_rtos.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "nvs.h"
#include "osi/alarm.h"
#include "osi/allocator.h"
#include "osi/config.h"
#include "osi/fixed_queue.h"
#include "btm_int.h"
#include "l2c_int.h"
#include "port_int.h"
#include "bt_ctrl.h"
#include "fake_rom.h"
#include "host_env.h"

static int g_fail, g_checks;
#define CHECK(cond, ...)                                                                                              \
    do {                                                                                                              \
        g_checks++;                                                                                                   \
        if (!(cond)) {                                                                                                \
            g_fail++;                                                                                                 \
            bth_log("FAIL %s:%d: ", __FILE__, __LINE__);                                                              \
            bth_log(__VA_ARGS__);                                                                                     \
            bth_log("\n");                                                                                            \
        }                                                                                                             \
    } while (0)

/* ------------------------------------------------------------------------------------------------------------- */
/* watchdog report (the watchdog thread itself lives in host_main.c, which is built without bt_port's pthread.h)   */
/* ------------------------------------------------------------------------------------------------------------- */
static uint64_t mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

void bth_hang_report(void)
{
    bt_ctrl_debug_t d;
    bt_ctrl_get_debug(&d);
    fprintf(stderr, "  bt_ctrl state %u admission %u dlv_open %u fwd_pending %u tx_free %u evt_used %u acl_used %u, "
            "bluedroid status %d\n", d.state, d.admission_open, d.dlv_open, d.fwd_pending, (unsigned)d.tx_free,
            (unsigned)d.evt_used, (unsigned)d.acl_used, (int)esp_bluedroid_get_status());
}

/* ------------------------------------------------------------------------------------------------------------- */
/* GAP observation                                                                                                */
/* ------------------------------------------------------------------------------------------------------------- */
static volatile int s_name_evt;
static char s_name[64];

/* BTC hands callbacks the copy it placed right after the 4-byte btc_msg_t: 4-aligned (fine on Cortex-M4), not
 * 8-aligned as x86-64 wants for this pointer-holding union (see the Makefile's alignment note). */
__attribute__((no_sanitize("alignment")))
static void gap_cb(esp_bt_gap_cb_event_t e, esp_bt_gap_cb_param_t *p)
{
    if (e == ESP_BT_GAP_GET_DEV_NAME_CMPL_EVT) {
        if (p->get_dev_name_cmpl.status == ESP_BT_STATUS_SUCCESS && p->get_dev_name_cmpl.name != NULL) {
            strncpy(s_name, p->get_dev_name_cmpl.name, sizeof(s_name) - 1u);
        }
        s_name_evt++;
    }
}

/* Last forwarded ROM command with this request id (fake ROM command log), or NULL. Caller holds the ROM lock. */
static const fake_cmd_rec_t *last_cmd(uint16_t id)
{
    for (uint32_t i = fake_rom.n_cmds; i > 0u; i--) {
        if (fake_rom.cmds[i - 1u].id == id) {
            return &fake_rom.cmds[i - 1u];
        }
    }
    return NULL;
}

/* The fake ROM keeps the first 64 forwarded commands; scenarios that inspect them start from an empty log. */
static void rom_log_clear(void)
{
    bth_rom_lock();
    fake_rom.n_cmds = 0u;
    bth_rom_unlock();
}

static int wait_until(volatile int *flag, int want, uint32_t ms)
{
    for (uint32_t t = 0u; t < ms; t += 5u) {
        if (*flag >= want) {
            return 1;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return *flag >= want;
}

/* ------------------------------------------------------------------------------------------------------------- */
/* lifecycle                                                                                                      */
/* ------------------------------------------------------------------------------------------------------------- */
typedef struct {
    size_t bytes, blocks;
    UBaseType_t tasks;
    uint32_t timers;
} baseline_t;

static baseline_t snap(void)
{
    baseline_t b;
    bth_heap_stats_t h;
    bth_heap_stats(&h);
    b.bytes = h.live_bytes;
    b.blocks = h.live_blocks;
    b.tasks = uxTaskGetNumberOfTasks();
    b.timers = bth_timers_in_use();
    return b;
}

/* Self-deleted tasks are freed by the idle task: give it time, then compare. Returns 1 when back at baseline. */
static int settle_to(const baseline_t *base, baseline_t *now)
{
    for (int i = 0; i < 400; i++) {
        *now = snap();
        if (now->bytes == base->bytes && now->blocks == base->blocks && now->tasks == base->tasks &&
            now->timers == base->timers) {
            return 1;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return 0;
}

static void check_controller_clean(const char *where)
{
    bt_ctrl_stats_t s;
    bt_ctrl_get_stats(&s);
    bth_rom_lock();
    uint32_t rom_errors = fake_rom.errors;
    char first[160];
    memcpy(first, fake_rom.first_error, sizeof(first));
    bth_rom_unlock();
    CHECK(rom_errors == 0u, "%s: fake ROM contract error: %s", where, first);
    CHECK(s.cmd_unknown == 0u, "%s: %u unknown opcodes (last %04X)", where, s.cmd_unknown, s.unknown_opcode_last);
    CHECK(s.mandatory_fwd_fail == 0u, "%s: mandatory FWD failed", where);
    CHECK(s.tx_contract_violation == 0u && s.tx_malformed == 0u, "%s: host TX contract violation", where);
    CHECK(s.invariant == 0u && s.lock_violations == 0u, "%s: bt_ctrl invariant/lock violation", where);
    CHECK(bth_ctrl_faults() == 0u, "%s: BT fault posted (first code %u)", where, bth_ctrl_first_fault());
    CHECK(bth_hci_cmd_timeouts() == 0u, "%s: HCI command timeout (patch 0007)", where);
}

static esp_err_t do_init(void)
{
    CHECK(bth_ctrl_open() == 0, "bt_ctrl_open / attach");
    bth_step("esp_bluedroid_init", 20000u);
    esp_err_t e = esp_bluedroid_init();
    bth_step_done();
    return e;
}

static esp_err_t do_enable(void)
{
    bth_step("esp_bluedroid_enable", 20000u);
    esp_err_t e = esp_bluedroid_enable();
    bth_step_done();
    return e;
}

/* disable (if enabled) -> quiesce bt_ctrl deliveries -> deinit (contract §2: bt_dlv quiesced before deinit). */
static void do_teardown(void)
{
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
        bth_step("esp_bluedroid_disable", 20000u);
        CHECK(esp_bluedroid_disable() == ESP_OK, "disable");
        bth_step_done();
    }
    bth_step("bt_ctrl close", 5000u);
    int st = bth_ctrl_close(4000u);
    bth_step_done();
    CHECK(st == BT_CTRL_STOP_OK, "bt_ctrl shutdown status %d", st);
    if (esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_UNINITIALIZED) {
        bth_step("esp_bluedroid_deinit", 20000u);
        CHECK(esp_bluedroid_deinit() == ESP_OK, "deinit");
        bth_step_done();
    }
    CHECK(esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_UNINITIALIZED, "status after deinit %d",
          (int)esp_bluedroid_get_status());
}

/* ------------------------------------------------------------------------------------------------------------- */
/* scenarios                                                                                                      */
/* ------------------------------------------------------------------------------------------------------------- */
static void scenario_enable_gap_disable(const baseline_t *base)
{
    bth_log("[1] esp_bluedroid_init + enable\n");
    rom_log_clear();
    uint64_t t0 = mono_us();
    CHECK(do_init() == ESP_OK, "esp_bluedroid_init");
    CHECK(do_enable() == ESP_OK, "esp_bluedroid_enable");
    CHECK(esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED, "status %d", (int)esp_bluedroid_get_status());
    bth_log("    ENABLED after %u ms\n", (unsigned)((mono_us() - t0) / 1000u));
    check_controller_clean("enable");

    bth_log("[2] GAP: set device name + scan mode (connectable, general discoverable)\n");
    static const char k_name[] = "openfw-host";
    CHECK(esp_bt_gap_register_callback(gap_cb) == ESP_OK, "gap register");
    CHECK(esp_bt_gap_set_device_name(k_name) == ESP_OK, "set name");
    CHECK(esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE) == ESP_OK, "set scan mode");
    s_name_evt = 0;
    s_name[0] = '\0';
    CHECK(esp_bt_gap_get_device_name() == ESP_OK, "get name");
    bth_step("GAP get name event", 5000u);
    CHECK(wait_until(&s_name_evt, 1, 4000u), "no ESP_BT_GAP_GET_DEV_NAME_CMPL_EVT");
    bth_step_done();
    CHECK(strcmp(s_name, k_name) == 0, "get name returned '%s'", s_name);
    /* the commands reached the (fake) ROM: 0C13 Write Local Name (E025, name first) and 0C1A Write Scan Enable
     * (E02C, 0x03 = inquiry + page scan); BT_CTRL_OPCODE_TABLE.md §8 rows 0C13/0C1A. */
    int name_ok = 0, scan_ok = 0;
    for (int i = 0; i < 200 && !(name_ok && scan_ok); i++) {
        bth_rom_lock();
        const fake_cmd_rec_t *n = last_cmd(0xE025u);
        const fake_cmd_rec_t *s = last_cmd(0xE02Cu);
        name_ok = n != NULL && n->len >= sizeof(k_name) && memcmp(n->data, k_name, sizeof(k_name)) == 0;
        scan_ok = s != NULL && s->len >= 1u && s->data[0] == 0x03u;
        bth_rom_unlock();
        if (!(name_ok && scan_ok)) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    CHECK(name_ok, "0C13 with the new name did not reach the ROM");
    CHECK(scan_ok, "0C1A scan enable 0x03 did not reach the ROM");
    check_controller_clean("gap");

    bth_log("[3] disable + deinit\n");
    do_teardown();
    check_controller_clean("teardown");
    baseline_t now;
    CHECK(settle_to(base, &now), "after one cycle: heap %zu B / %zu blocks (base %zu / %zu), tasks %lu (base %lu), "
          "timers %u (base %u)", now.bytes, now.blocks, base->bytes, base->blocks, (unsigned long)now.tasks,
          (unsigned long)base->tasks, now.timers, base->timers);
}

static void scenario_cycles(const baseline_t *base, int n)
{
    bth_log("[4] %d x (init, enable, GAP scan mode, disable, deinit): heap/tasks/alarms back to baseline\n", n);
    bth_heap_stats_t h0;
    bth_heap_stats(&h0);
    uint64_t t0 = mono_us();
    for (int i = 0; i < n && g_fail == 0; i++) {
        CHECK(do_init() == ESP_OK, "cycle %d init", i);
        CHECK(do_enable() == ESP_OK, "cycle %d enable", i);
        CHECK(esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE) == ESP_OK, "cycle %d scan", i);
        do_teardown();
        baseline_t now;
        CHECK(settle_to(base, &now), "cycle %d: heap %zu B / %zu blocks (base %zu / %zu), tasks %lu (base %lu), "
              "timers %u (base %u)", i, now.bytes, now.blocks, base->bytes, base->blocks, (unsigned long)now.tasks,
              (unsigned long)base->tasks, now.timers, base->timers);
        if ((i + 1) % 50 == 0) {
            bth_log("    %d cycles, %u ms\n", i + 1, (unsigned)((mono_us() - t0) / 1000u));
        }
    }
    check_controller_clean("cycles");
    bth_heap_stats_t h1;
    bth_heap_stats(&h1);
    bth_log("    %llu allocations, peak %zu B live\n", (unsigned long long)(h1.allocs - h0.allocs), h1.peak_bytes);
}

static bt_ctrl_stats_t ctrl_stats(void)
{
    bt_ctrl_stats_t s;
    bt_ctrl_get_stats(&s);
    return s;
}

static uint32_t rom_cmd_count(uint16_t id)
{
    bth_rom_lock();
    uint32_t n = 0u;
    for (uint32_t i = 0; i < fake_rom.n_cmds; i++) {
        n += fake_rom.cmds[i].id == id;
    }
    bth_rom_unlock();
    return n;
}

static void inject_acl(int n)
{
    uint8_t data[64];
    for (int i = 0; i < (int)sizeof(data); i++) {
        data[i] = (uint8_t)(i * 3);
    }
    data[0] = 60;                       /* L2CAP basic header: length 60, CID 0x0040 (no channel: L2CAP drops it) */
    data[1] = 0;
    data[2] = 0x40;
    data[3] = 0;
    bth_rom_lock();
    for (int i = 0; i < n; i++) {
        CHECK(fake_rom_inject_acl(0x80, 2, data, sizeof(data)) == 0, "inject ACL %d", i);
    }
    bth_rom_unlock();
    bth_ctrl_kick();
}

/* Wait until bt_ctrl has received at least `want` C2H credits back from the host (0C35). */
static int wait_c2h_returned(uint32_t want, uint32_t ms)
{
    for (uint32_t t = 0u; t < ms; t += 2u) {
        if (ctrl_stats().c2h_returned >= want) {
            return 1;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return ctrl_stats().c2h_returned >= want;
}

/* Patch 0010 through the real stack (contract §13.4, plan M1 credit window): with zero host command credits (a
 * forwarded command's reply withheld by the ROM) and an ordinary command queued behind it, Bluedroid's C2H credit
 * return (0C35, NOACK) must still leave hciT, reach bt_ctrl, and resume inbound ACL; the queued command must stay
 * queued until the withheld reply arrives. ACL goes to handle 0x0080, which Bluedroid has no link for: L2CAP drops the
 * data and the credit is returned all the same. */
static void scenario_noack_zero_credits(const baseline_t *base)
{
    bth_log("[5] patch 0010: 0C35 leaves hciT with zero command credits and a command queued ahead of it\n");
    rom_log_clear();
    CHECK(do_init() == ESP_OK, "init");
    CHECK(do_enable() == ESP_OK, "enable");
    bth_rom_lock();
    fake_rom_link(0, true);
    bth_rom_unlock();
    bt_ctrl_stats_t s0 = ctrl_stats();

    bth_step("C2H credits for a full window", 5000u);
    inject_acl(4);                       /* a full window: Bluedroid flushes at C2H_CREDIT_FLUSH_MIN = 4 */
    CHECK(wait_c2h_returned(s0.c2h_returned + 4u, 3000u), "credits for 4 ACL packets not returned (%u)",
          ctrl_stats().c2h_returned - s0.c2h_returned);
    bth_step_done();

    bth_step("zero command credits", 5000u);
    bth_rom_lock();
    fake_rom.hold_replies = true;        /* the ROM swallows the next forwarded command's reply */
    bth_rom_unlock();
    uint32_t e02c_before = rom_cmd_count(0xE02Cu);
    CHECK(esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE) == ESP_OK, "scan mode");
    for (int i = 0; i < 400 && rom_cmd_count(0xE02Cu) == e02c_before; i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    /* BTM writes discoverability first (0C1A = 0x01, inquiry scan); the ROM withholds its reply, so the connectability
     * write (0x03) is already credit-blocked behind it. */
    int scan_held = rom_cmd_count(0xE02Cu) == e02c_before + 1u;
    uint32_t e025_before = rom_cmd_count(0xE025u);
    CHECK(scan_held, "the first 0C1A did not reach the ROM (or more than one did)");
    CHECK(esp_bt_gap_set_device_name("held-behind") == ESP_OK, "set name");
    vTaskDelay(pdMS_TO_TICKS(50));
    bt_ctrl_debug_t d;
    bt_ctrl_get_debug(&d);
    CHECK(d.rom_cmd_credits == 0u && d.fwd_pending == 1u, "ROM command credit not held (%u, %u)", d.rom_cmd_credits,
          d.fwd_pending);
    bth_step_done();

    bth_step("0C35 at zero command credits", 5000u);
    bt_ctrl_stats_t s1 = ctrl_stats();
    inject_acl(6);                       /* 4 delivered (window), 2 held by bt_ctrl until credits come back */
    CHECK(wait_c2h_returned(s1.c2h_returned + 6u, 3000u), "credits not returned at zero command credits: %u of 6 "
          "(patch 0010 missing?)", ctrl_stats().c2h_returned - s1.c2h_returned);
    bt_ctrl_stats_t s2 = ctrl_stats();
    CHECK(s2.dlv_acl - s1.dlv_acl == 6u, "inbound ACL did not resume: %u of 6 delivered", s2.dlv_acl - s1.dlv_acl);
    CHECK(s2.tx_noack > s1.tx_noack, "no NOACK command reached bt_ctrl");
    CHECK(s2.c2h_invalid == 0u && s2.c2h_excess == 0u && s2.c2h_malformed == 0u, "bad credit return");
    CHECK(rom_cmd_count(0xE025u) == e025_before, "0C13 overtook the withheld 0C1A reply (host credit window broken)");
    bth_step_done();

    bth_step("release the withheld reply", 5000u);
    bth_rom_lock();
    fake_rom.hold_replies = false;
    fake_rom_release_held();
    bth_rom_unlock();
    bth_ctrl_kick();
    int sent = 0;
    for (int i = 0; i < 400 && !sent; i++) {
        sent = rom_cmd_count(0xE025u) > e025_before;
        if (!sent) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    CHECK(sent, "queued 0C13 never left after the withheld reply was released");
    bth_step_done();
    check_controller_clean("noack");
    bth_rom_lock();
    fake_rom_link(0, false);
    bth_rom_unlock();
    do_teardown();
    baseline_t now;
    CHECK(settle_to(base, &now), "after the NOACK scenario: heap %zu B / %zu blocks (base %zu / %zu), tasks %lu, "
          "timers %u", now.bytes, now.blocks, base->bytes, base->blocks, (unsigned long)now.tasks, now.timers);
}

/* Patch 0009 directly (contract §13.2/§13.4): the vendored fixed_queue.c under the tracked allocator. A failed
 * list_append() must hand the enqueue_sem slot back, otherwise the queue shrinks by one slot per failure. The
 * allocation-failure sweep cannot see that: 0008 frees the copy and returns -1 either way, and losing 1 of the RX
 * queue's 254 slots changes nothing observable during enable. Capacity 2 and timeout 0 make every lost slot visible:
 * without 0009, the third failing enqueue already fails at the semaphore (2 injections, not 3) and, once the
 * allocator works again, the first enqueue finds no free slot. The capacity bound is checked too (the slot must come
 * back once, not twice). */
static void scenario_fixed_queue_slot(void)
{
    bth_log("[0] patch 0009: fixed_queue_enqueue() returns the slot when list_append() fails\n");
    static int items[3];
    bth_heap_stats_t h0, h1;
    bth_heap_stats(&h0);
    fixed_queue_t *q = fixed_queue_new(2u);
    CHECK(q != NULL, "fixed_queue_new(2)");
    if (q == NULL) {
        return;
    }
    bth_heap_stats_t ha, hb;
    bth_heap_stats(&ha);
    bth_heap_fail_arm(1u, true);            /* every allocation fails: list_append()'s node */
    bool r0 = fixed_queue_enqueue(q, &items[0], 0u);
    bool r1 = fixed_queue_enqueue(q, &items[1], 0u);
    bool r2 = fixed_queue_enqueue(q, &items[2], 0u);
    bth_heap_stats(&hb);
    bth_heap_fail_disarm();
    CHECK(!r0 && !r1 && !r2, "enqueue succeeded with the allocator failing (%d %d %d)", r0, r1, r2);
    CHECK(hb.injected - ha.injected == 3u, "%llu node allocations failed, want 3: the semaphore ran out of slots "
          "(patch 0009 missing?)", (unsigned long long)(hb.injected - ha.injected));
    CHECK(fixed_queue_length(q) == 0u, "length %zu after failed enqueues", fixed_queue_length(q));
    CHECK(fixed_queue_enqueue(q, &items[0], 0u), "first enqueue after the failures: no free slot (patch 0009 missing?)");
    CHECK(fixed_queue_enqueue(q, &items[1], 0u), "second enqueue after the failures: no free slot");
    CHECK(!fixed_queue_enqueue(q, &items[2], 0u), "third enqueue into a full capacity-2 queue succeeded (slot over-"
          "returned)");
    CHECK(fixed_queue_length(q) == 2u, "length %zu, want 2", fixed_queue_length(q));
    CHECK(fixed_queue_dequeue(q, 0u) == &items[0], "dequeue order (first)");
    CHECK(fixed_queue_dequeue(q, 0u) == &items[1], "dequeue order (second)");
    CHECK(fixed_queue_dequeue(q, 0u) == NULL, "dequeue from an empty queue");
    fixed_queue_free(q, NULL);
    bth_heap_stats(&h1);
    CHECK(h1.live_bytes == h0.live_bytes && h1.live_blocks == h0.live_blocks, "fixed_queue heap %zu B / %zu blocks "
          "(before %zu / %zu)", h1.live_bytes, h1.live_blocks, h0.live_bytes, h0.live_blocks);
}

/* Patch 0029: if a higher-priority task preempts BTC right after bt_alarm_drain() pops an expired osi_alarm (before
 * alarm_cb_handler() runs) and frees + reallocates the same alarm_cbs[] slot without arming the new alarm,
 * alarm_cb_handler() must revalidate under alarm_mutex and drop the stale delivery instead of firing the new
 * callback with the new cb_data. */
static TaskHandle_t s_p29_preempt_task, s_p29_btc_task;
static osi_alarm_t *s_p29_a1, *s_p29_a2;
static volatile int s_p29_cb1_hits, s_p29_cb2_hits, s_p29_preempted;
static int s_p29_arg1 = 0x1111, s_p29_arg2 = 0x2222;

static void p29_cb1(void *arg) { if (arg == &s_p29_arg1) s_p29_cb1_hits++; }
static void p29_cb2(void *arg) { (void)arg; s_p29_cb2_hits++; }

static void p29_drain_hook(void)
{
    s_p29_btc_task = xTaskGetCurrentTaskHandle();
    xTaskNotifyGive(s_p29_preempt_task);
    (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));   /* deterministic handoff even under BTH_PREEMPTION=0 */
}

static void p29_preempt_fn(void *arg)
{
    (void)arg;
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(4000)) != 0u) {
        osi_alarm_free(s_p29_a1);
        s_p29_a1 = NULL;
        /* Allocate into the freshly-freed alarm_cbs[] slot, WITHOUT calling osi_alarm_set(). */
        s_p29_a2 = osi_alarm_new("p29_b", p29_cb2, &s_p29_arg2, 0);
        s_p29_preempted = 1;
        xTaskNotifyGive(s_p29_btc_task);
    }
    vTaskDelete(NULL);
}

static void scenario_alarm_preempt_revalidate(const baseline_t *base)
{
    bth_log("[0b] patch 0029: osi_alarm revalidates under alarm_mutex when preempted by free+new\n");
    CHECK(do_init() == ESP_OK, "p29 init");
    s_p29_cb1_hits = s_p29_cb2_hits = s_p29_preempted = 0;
    s_p29_a1 = s_p29_a2 = NULL;
    CHECK(xTaskCreate(p29_preempt_fn, "p29_hp", 4096, NULL, configMAX_PRIORITIES - 1, &s_p29_preempt_task) == pdPASS,
          "create p29_hp");
    s_p29_a1 = osi_alarm_new("p29_a", p29_cb1, &s_p29_arg1, 0);
    CHECK(s_p29_a1 != NULL, "osi_alarm_new a1");
    bth_alarm_arm_drain_exit_hook(p29_drain_hook);
    CHECK(osi_alarm_set(s_p29_a1, 5) == OSI_ALARM_ERR_PASS, "osi_alarm_set a1");
    bth_step("patch 0029 preemption", 5000u);
    CHECK(wait_until(&s_p29_preempted, 1, 3000u), "p29 drain hook never fired");
    bth_step_done();
    vTaskDelay(pdMS_TO_TICKS(30));
    CHECK(s_p29_a2 != NULL, "osi_alarm_new a2");
    CHECK(s_p29_cb1_hits == 0 && s_p29_cb2_hits == 0,
          "stale delivery fired across free+new (cb1=%d, unarmed cb2=%d; patch 0029 missing?)",
          s_p29_cb1_hits, s_p29_cb2_hits);
    if (s_p29_a2 != NULL) {
        osi_alarm_free(s_p29_a2);
        s_p29_a2 = NULL;
    }
    do_teardown();
    baseline_t now;
    CHECK(settle_to(base, &now), "after patch 0029: heap %zu/%zu, tasks %lu, timers %u",
          now.bytes, now.blocks, (unsigned long)now.tasks, now.timers);
}

/* Patch 0030: if hci_host_thread is sleeping in openfw_hcif_handoff_alloc()'s OOM retry loop when
 * esp_bluedroid_deinit() enters hci_shut_down(), hci_shut_down() must stop hci_host_thread BEFORE tearing down
 * hal/rx_q and hci_layer_deinit_env() (commands_pending_response_lock, command_queue). */
static void scenario_deinit_hcif_handoff_oom(const baseline_t *base)
{
    bth_log("[0c] patch 0030: hci_shut_down() stops hci_host_thread before freeing HCI env\n");
    rom_log_clear();
    CHECK(do_init() == ESP_OK, "p30 init");
    CHECK(do_enable() == ESP_OK, "p30 enable");
    bth_rom_lock();
    fake_rom.hold_replies = true;
    bth_rom_unlock();
    uint32_t e025_before = rom_cmd_count(0xE025u);
    CHECK(esp_bt_gap_set_device_name("p30-hold") == ESP_OK, "p30 set name");
    for (int i = 0; i < 400 && rom_cmd_count(0xE025u) == e025_before; i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    CHECK(rom_cmd_count(0xE025u) == e025_before + 1u, "p30 0C13 not held");
    bth_step("p30 disable", 20000u);
    CHECK(esp_bluedroid_disable() == ESP_OK, "p30 disable");
    bth_step_done();

    /* Let host_recv_pkt_cb's 2 allocations (BT_HDR + list node) succeed, then stall openfw_hcif_handoff_alloc. */
    bth_heap_fail_arm(3u, true);
    bth_rom_lock();
    fake_rom.hold_replies = false;
    fake_rom_release_held();
    bth_rom_unlock();
    bth_ctrl_kick();
    bth_heap_stats_t hs;
    for (int i = 0; i < 200; i++) {
        bth_heap_stats(&hs);
        if (hs.injected >= 1u) {
            break;
        }
        vTaskDelay(1);
    }
    bth_heap_fail_disarm();
    CHECK(bth_ctrl_close(4000u) == BT_CTRL_STOP_OK, "p30 bt_ctrl close");
    /* Allow esp_bluedroid_deinit()'s 3 entry allocs (future + btc msg), keep openfw_hcif_handoff_alloc failing. */
    bth_heap_fail_arm(4u, true);
    bth_step("p30 deinit", 20000u);
    CHECK(esp_bluedroid_deinit() == ESP_OK, "p30 deinit");
    bth_step_done();
    bth_heap_fail_disarm();
    baseline_t now;
    CHECK(settle_to(base, &now), "after patch 0030: heap %zu/%zu, tasks %lu, timers %u",
          now.bytes, now.blocks, (unsigned long)now.tasks, now.timers);
}

/* Patch 0031: bta_sys_free() left bta_alarm_hash_map non-NULL after hash_map_free(). On a FIRST boot cycle (what
 * run_sweep.py tests, one fresh process per point), bta_alarm_hash_map starts NULL; on a SECOND init in the same
 * boot that fails inside btu_init_core() (after btu_core_started = true, before bta_sys_init()), cleanup runs
 * btu_task_shut_down() -> bta_sys_free() -> double-free of the first cycle's hash map. */
static void scenario_bta_sys_double_free(const baseline_t *base)
{
    bth_log("[0d] patch 0031: bta_sys_free() clears bta_alarm_hash_map across a later failed init\n");
    bth_heap_count_start();
    CHECK(do_init() == ESP_OK, "p31 first init");
    uint64_t total = bth_heap_counted();
    do_teardown();
    CHECK(total > 10u, "init allocs = %llu", (unsigned long long)total);
    /* Sweep every init allocation on a SECOND cycle in the same process (where globals hold post-deinit state). */
    for (uint64_t k = 1u; k <= total && g_fail == 0; k++) {
        CHECK(bth_ctrl_open() == 0, "p31 ctrl_open");
        bth_heap_fail_arm(k, false);
        esp_err_t e = esp_bluedroid_init();
        bth_heap_fail_disarm();
        if (e == ESP_OK) {
            CHECK(esp_bluedroid_deinit() == ESP_OK, "p31 deinit");
        }
        CHECK(bth_ctrl_close(4000u) == BT_CTRL_STOP_OK, "p31 ctrl_close");
        baseline_t now;
        CHECK(settle_to(base, &now), "after patch 0031 k=%llu: heap %zu/%zu, tasks %lu, timers %u",
              (unsigned long long)k, now.bytes, now.blocks, (unsigned long)now.tasks, now.timers);
    }
}

/* Patch 0032: (a) config_parse() allocated exact buf_size bytes and ran strchr(p_line_bgn, '\n') without a trailing
 * NUL guard, reading out-of-bounds heap memory when bt_cfg_key0 has no newline; (b) config_save() left stale
 * bt_cfg_key1+ blobs in NVS when the config shrank below CONFIG_FILE_MAX_SIZE (1536 B), wasting space in the 4 KiB
 * bt_store quota (BT_STORE_DATA_MAX). */
static void scenario_config_parse_and_shrink(const baseline_t *base)
{
    bth_log("[0e] patch 0032: osi/config NUL-terminates blob buffer and erases stale chunks on shrink\n");
    nvs_handle_t h = 0;
    CHECK(nvs_open("p32_cfg", NVS_READWRITE, &h) == ESP_OK, "p32 nvs_open");
    static const char k_no_nl[] = "[Sec]\nKey = no_newline!!";
    CHECK(nvs_set_blob(h, "bt_cfg_key0", k_no_nl, strlen(k_no_nl)) == ESP_OK, "p32 set unterminated blob");
    config_t *cfg = config_new("p32_cfg");
    CHECK(cfg != NULL, "p32 config_new on unterminated blob");
    if (cfg != NULL) {
        config_free(cfg);
    }

    /* Multi-chunk save (>1536 B) followed by shrink (<1536 B) must erase bt_cfg_key1. */
    cfg = config_new_empty();
    CHECK(cfg != NULL, "p32 config_new_empty");
    char val[200];
    memset(val, 'A', sizeof(val) - 1u);
    val[sizeof(val) - 1u] = '\0';
    for (int i = 0; i < 9; i++) {
        char sec[16];
        snprintf(sec, sizeof(sec), "S%d", i);
        config_set_string(cfg, sec, "Data", val, false);
    }
    CHECK(config_save(cfg, "p32_cfg"), "p32 save >1536 B");
    size_t c1_len = 0;
    CHECK(nvs_get_blob(h, "bt_cfg_key1", NULL, &c1_len) == ESP_OK && c1_len > 0u, "p32 bt_cfg_key1 written");
    for (int i = 1; i < 9; i++) {
        char sec[16];
        snprintf(sec, sizeof(sec), "S%d", i);
        config_remove_section(cfg, sec);
    }
    CHECK(config_save(cfg, "p32_cfg"), "p32 save shrunk <1536 B");
    CHECK(nvs_get_blob(h, "bt_cfg_key1", NULL, &c1_len) == ESP_ERR_NVS_NOT_FOUND,
          "stale bt_cfg_key1 survived config shrink (patch 0032 missing?)");
    config_free(cfg);
    CHECK(nvs_erase_all(h) == ESP_OK, "p32 erase_all");
    nvs_close(h);
    baseline_t now;
    CHECK(settle_to(base, &now), "after patch 0032: heap %zu/%zu", now.bytes, now.blocks);
}

/* Patch 0033: a valid 4-byte zero-payload L2CAP frame (p_msg->len == 8: 4 B HCI ACL hdr + 4 B L2CAP hdr) arriving
 * for an unknown handle (e.g. racing ahead of Connection Complete or late on a detached handle) caused
 * l2c_rcv_acl_data() to read a 9th byte (cmd_code) past the end of the heap-allocated BT_HDR while still needing to
 * return the C2H ACL credit. */
static void scenario_reconnect_queues(void)
{
    CHECK(do_init() == ESP_OK, "reconnect queues init");
    CHECK(do_enable() == ESP_OK, "reconnect queues enable");
    /* The stack is idle. A server port keeps its handle across an RFCOMM close. */
    BD_ADDR peer = {1, 2, 3, 4, 5, 6};
    tPORT *port = port_allocate_port(2, peer);
    CHECK(port != NULL, "allocate test port");
    if (port) {
        port->keep_port_handle = TRUE;
        bth_heap_fail_arm(1, true);
        port_release_port(port);
        bth_heap_fail_disarm();
        CHECK(port->rx.queue && port->tx.queue, "retained port lost its queues");
        port->keep_port_handle = FALSE;
        port_release_port(port);
    }
    bth_heap_fail_arm(1, true);
    btm_sec_dev_rec_cback_event(NULL, BTM_SUCCESS, FALSE);
    bth_heap_fail_disarm();
    CHECK(btm_cb.sec_pending_q != NULL, "security completion lost its live request queue (empty)");
    btm_sec_dev_rec_cback_event(NULL, BTM_SUCCESS, FALSE);

    /* Non-empty sec_pending_q under OOM: must drain in-place and keep sec_pending_q alive. */
    tBTM_SEC_QUEUE_ENTRY *qe = (tBTM_SEC_QUEUE_ENTRY *)osi_calloc(sizeof(*qe));
    CHECK(qe != NULL, "allocate sec_pending_q test entry");
    if (qe != NULL) {
        memcpy(qe->bd_addr, peer, BD_ADDR_LEN);
        qe->psm = BT_PSM_RFCOMM;
        CHECK(fixed_queue_enqueue(btm_cb.sec_pending_q, qe, FIXED_QUEUE_MAX_TIMEOUT), "enqueue sec_pending_q");
        bth_heap_fail_arm(1, true);
        btm_sec_dev_rec_cback_event(NULL, BTM_SUCCESS, FALSE);
        bth_heap_fail_disarm();
        CHECK(btm_cb.sec_pending_q != NULL, "security completion lost its live request queue (non-empty)");
        CHECK(fixed_queue_is_empty(btm_cb.sec_pending_q), "sec_pending_q entry was not drained under OOM");
    }

    /* l2cu_allocate_ccb() under OOM on each queue allocation must fail cleanly without a NULL-queue CCB. */
    bool ccb_ok = false;
    for (int fail_at = 1; fail_at <= 32; fail_at++) {
        bth_heap_fail_arm(fail_at, true);
        tL2C_CCB *ccb = l2cu_allocate_ccb(NULL, 0);
        bth_heap_fail_disarm();
        if (ccb != NULL) {
            CHECK(ccb->xmit_hold_q != NULL && ccb->fcrb.srej_rcv_hold_q != NULL &&
                  ccb->fcrb.retrans_q != NULL && ccb->fcrb.waiting_for_ack_q != NULL,
                  "l2cu_allocate_ccb returned a CCB with a NULL queue");
            l2cu_release_ccb(ccb);
            ccb_ok = true;
            break;
        }
    }
    CHECK(ccb_ok, "l2cu_allocate_ccb did not recover after OOM sweep");
    do_teardown();
}

static void scenario_short_acl_unknown_handle(const baseline_t *base)
{
    bth_log("[0f] patch 0033: 4-byte zero-payload L2CAP ACL on unknown handle returns C2H credit without over-read\n");
    CHECK(do_init() == ESP_OK, "p33 init");
    CHECK(do_enable() == ESP_OK, "p33 enable");
    bth_rom_lock();
    fake_rom_link(0, true);
    uint8_t empty_l2c[4] = { 0x00, 0x00, 0x01, 0x00 };   /* L2CAP len=0, CID=0x0001 (signalling), no cmd_code byte */
    bt_ctrl_stats_t s0 = ctrl_stats();
    for (int i = 0; i < 4; i++) {
        CHECK(fake_rom_inject_acl(0x80u, 2u, empty_l2c, sizeof(empty_l2c)) == 0, "p33 inject 4 B ACL %d", i);
    }
    bth_rom_unlock();
    bth_ctrl_kick();
    CHECK(wait_c2h_returned(s0.c2h_returned + 4u, 3000u), "p33 C2H credits not returned for 4-byte ACL frames");
    bth_rom_lock();
    fake_rom_link(0, false);
    bth_rom_unlock();
    do_teardown();
    baseline_t now;
    CHECK(settle_to(base, &now), "after patch 0033: heap %zu/%zu, tasks %lu, timers %u",
          now.bytes, now.blocks, (unsigned long)now.tasks, now.timers);
}

/* Allocation-failure sweep (plan M1 "general rule"; run_sweep.py). One mode per lifecycle call: the stack is brought
 * to the state before that call, the N-th allocation attempt made while the call runs (all tasks) fails, then:
 *   - the call returned ESP_OK, or an error with the API state unchanged (a clean failure);
 *   - teardown from there works: a failed disable is retried (the API stays ENABLED, so a recovery has to disable
 *     again), a failed deinit is retried, then heap bytes/blocks, tasks and esp_timer slots are back at the baseline;
 *   - a following clean cycle (init, enable, disable, deinit) still succeeds and returns to the baseline, so a failure
 *     leaves nothing half-initialised behind that blocks a later retry. */
typedef enum { SWEEP_INIT, SWEEP_ENABLE, SWEEP_DISABLE, SWEEP_DEINIT, SWEEP_MODES } sweep_mode_t;
static const char *const k_sweep_mode[SWEEP_MODES] = {"init", "enable", "disable", "deinit"};

static int sweep_mode_of(const char *name, sweep_mode_t *m)
{
    for (int i = 0; i < SWEEP_MODES; i++) {
        if (strcmp(name, k_sweep_mode[i]) == 0) {
            *m = (sweep_mode_t)i;
            return 1;
        }
    }
    return 0;
}

/* State before the call under test: bt_ctrl open (init); initialised (enable); enabled (disable); disabled with
 * bt_ctrl deliveries quiesced (deinit, contract §2). */
static void sweep_prepare(sweep_mode_t m)
{
    CHECK(bth_ctrl_open() == 0, "bt_ctrl_open / attach");
    if (m >= SWEEP_ENABLE) {
        bth_step("esp_bluedroid_init", 20000u);
        CHECK(esp_bluedroid_init() == ESP_OK, "init");
        bth_step_done();
    }
    if (m >= SWEEP_DISABLE) {
        CHECK(do_enable() == ESP_OK, "enable");
    }
    if (m == SWEEP_DEINIT) {
        bth_step("esp_bluedroid_disable", 20000u);
        CHECK(esp_bluedroid_disable() == ESP_OK, "disable");
        bth_step_done();
        bth_step("bt_ctrl close", 5000u);
        CHECK(bth_ctrl_close(4000u) == BT_CTRL_STOP_OK, "bt_ctrl shutdown");
        bth_step_done();
    }
}

static esp_err_t sweep_call(sweep_mode_t m)
{
    static const char *const step[SWEEP_MODES] = {"esp_bluedroid_init (swept)", "esp_bluedroid_enable (swept)",
                                                  "esp_bluedroid_disable (swept)", "esp_bluedroid_deinit (swept)"};
    esp_err_t e = ESP_FAIL;
    bth_step(step[m], 20000u);
    switch (m) {
    case SWEEP_INIT: e = esp_bluedroid_init(); break;
    case SWEEP_ENABLE: e = esp_bluedroid_enable(); break;
    case SWEEP_DISABLE: e = esp_bluedroid_disable(); break;
    default: e = esp_bluedroid_deinit(); break;
    }
    bth_step_done();
    return e;
}

/* API state the call leaves behind on success and on a clean failure. */
static void sweep_check_state(sweep_mode_t m, esp_err_t e)
{
    static const esp_bluedroid_status_t ok[SWEEP_MODES] = {
        ESP_BLUEDROID_STATUS_INITIALIZED, ESP_BLUEDROID_STATUS_ENABLED, ESP_BLUEDROID_STATUS_INITIALIZED,
        ESP_BLUEDROID_STATUS_UNINITIALIZED};
    static const esp_bluedroid_status_t failed[SWEEP_MODES] = {
        ESP_BLUEDROID_STATUS_UNINITIALIZED, ESP_BLUEDROID_STATUS_INITIALIZED, ESP_BLUEDROID_STATUS_ENABLED,
        ESP_BLUEDROID_STATUS_INITIALIZED};
    esp_bluedroid_status_t want = e == ESP_OK ? ok[m] : failed[m];
    CHECK(esp_bluedroid_get_status() == want, "%s returned %d: status %d, want %d", k_sweep_mode[m], (int)e,
          (int)esp_bluedroid_get_status(), (int)want);
}

static void sweep_teardown(sweep_mode_t m)
{
    if (m != SWEEP_DEINIT) {
        do_teardown();      /* disables first when still ENABLED (a failed disable is retried here) */
        return;
    }
    if (esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_UNINITIALIZED) {
        bth_step("esp_bluedroid_deinit (retry)", 20000u);
        CHECK(esp_bluedroid_deinit() == ESP_OK, "deinit retry");
        bth_step_done();
    }
}

/* Allocation attempts made while the call under test runs (all tasks). */
static uint64_t sweep_count(sweep_mode_t m)
{
    sweep_prepare(m);
    bth_heap_count_start();
    CHECK(sweep_call(m) == ESP_OK, "%s", k_sweep_mode[m]);
    uint64_t n = bth_heap_counted();
    sweep_teardown(m);
    return n;
}

static int sweep_one(const baseline_t *base, sweep_mode_t m, uint64_t n)
{
    sweep_prepare(m);
    bth_heap_fail_arm(n, false);
    esp_err_t e = sweep_call(m);
    bth_heap_stats_t h;
    bth_heap_stats(&h);
    bth_heap_fail_disarm();
    /* A point beyond the attempts this run made tests nothing (run_sweep.py also rejects injected=0). */
    CHECK(h.injected == 1u, "sweep %llu: %llu allocations injected, want exactly 1", (unsigned long long)n,
          (unsigned long long)h.injected);
    const char *outcome = e == ESP_OK ? "OK" : "CLEAN_FAIL";
    sweep_check_state(m, e);
    if (m == SWEEP_INIT && e == ESP_OK) {
        /* an init that reports success must have built a usable stack (upstream ignores some failures, e.g. l2c_init
         * and sdp_init lists, and only falls over later): enable it before tearing down */
        CHECK(do_enable() == ESP_OK, "enable after a successful swept init");
    }
    check_controller_clean("sweep");
    sweep_teardown(m);
    baseline_t now;
    CHECK(settle_to(base, &now), "sweep %llu: heap %zu B / %zu blocks (base %zu / %zu), tasks %lu (base %lu), "
          "timers %u (base %u)", (unsigned long long)n, now.bytes, now.blocks, base->bytes, base->blocks,
          (unsigned long)now.tasks, (unsigned long)base->tasks, now.timers, base->timers);
    if (g_fail == 0) {
        /* retry: a clean cycle after the failure */
        CHECK(do_init() == ESP_OK, "retry init");
        CHECK(do_enable() == ESP_OK, "retry enable");
        do_teardown();
        check_controller_clean("sweep retry");
        CHECK(settle_to(base, &now), "sweep %llu retry: heap %zu B / %zu blocks (base %zu / %zu), tasks %lu, timers %u",
              (unsigned long long)n, now.bytes, now.blocks, base->bytes, base->blocks, (unsigned long)now.tasks,
              now.timers);
    }
    bth_log("SWEEP mode=%s n=%llu injected=%llu ra=%p outcome=%s dlv_retries=%u fail=%d\n", k_sweep_mode[m],
            (unsigned long long)n, (unsigned long long)h.injected, h.last_injected_ra, outcome, bth_dlv_retries(),
            g_fail);
    return g_fail == 0 ? 0 : 1;
}

/* ------------------------------------------------------------------------------------------------------------- */
/* main                                                                                                           */
/* ------------------------------------------------------------------------------------------------------------- */
int s_argc;
char **s_argv;
int bth_phone_scenario(const char *img_path);   /* test_phone.c */
int bth_hp_scenario(void);                      /* test_hp_link.c (test_bt_host_hp: headphones rows forwarded) */
int bth_headphones_scenario(const char *img);   /* test_headphones.c (test_bt_host_hp: scenario S) */
int bth_headphones_gated(const char *img);      /* test_headphones.c (test_bt_host: rows refused, scenario G) */

extern char _end[];   /* end of .bss (GNU ld) */

void bth_test_task(void *arg)
{
    (void)arg;
    /* Makefile: -no-pie keeps the image below 4 GiB for Bluedroid's UINT32 timer parameters. */
    CHECK((uintptr_t)_end < ((uintptr_t)1 << 32), "image end %p above 4 GiB: build is not -no-pie", (void *)_end);
    bth_step("harness init", 10000u);
    CHECK(bth_port_init() == 0, "bth_port_init");
    CHECK(bth_ctrl_init() == 0, "bth_ctrl_init (opcode table validation)");
    bth_step_done();
    vTaskDelay(pdMS_TO_TICKS(20));
    baseline_t base = snap();
    const char *mode = s_argc > 1 ? s_argv[1] : "all";
    int rc;
    sweep_mode_t sm = SWEEP_ENABLE;
    if (strcmp(mode, "sweep-count") == 0) {
        if (s_argc > 2 && !sweep_mode_of(s_argv[2], &sm)) {
            bth_log("unknown sweep mode %s\n", s_argv[2]);
            exit(2);
        }
        uint64_t n = sweep_count(sm);
        printf("SWEEP_ALLOCS %s %llu\n", k_sweep_mode[sm], (unsigned long long)n);
        rc = g_fail ? 1 : 0;
    } else if (strcmp(mode, "sweep-one") == 0 && s_argc > 2) {
        if (s_argc > 3 && !sweep_mode_of(s_argv[3], &sm)) {
            bth_log("unknown sweep mode %s\n", s_argv[3]);
            exit(2);
        }
        rc = sweep_one(&base, sm, strtoull(s_argv[2], NULL, 0));
    } else if (strcmp(mode, "fixedq") == 0) {
        scenario_fixed_queue_slot();
        rc = g_fail ? 1 : 0;
    } else if (strcmp(mode, "patch29") == 0) {
        scenario_alarm_preempt_revalidate(&base);
        rc = g_fail ? 1 : 0;
    } else if (strcmp(mode, "patch30") == 0) {
        scenario_deinit_hcif_handoff_oom(&base);
        rc = g_fail ? 1 : 0;
    } else if (strcmp(mode, "patch31") == 0) {
        scenario_bta_sys_double_free(&base);
        rc = g_fail ? 1 : 0;
    } else if (strcmp(mode, "patch32") == 0) {
        scenario_config_parse_and_shrink(&base);
        rc = g_fail ? 1 : 0;
    } else if (strcmp(mode, "reconnect-queues") == 0) {
        scenario_reconnect_queues();
        rc = g_fail ? 1 : 0;
    } else if (strcmp(mode, "patch33") == 0) {
        scenario_short_acl_unknown_handle(&base);
        rc = g_fail ? 1 : 0;
    } else if (strcmp(mode, "noack") == 0) {
        scenario_noack_zero_credits(&base);
        rc = g_fail ? 1 : 0;
    } else if (strcmp(mode, "phone") == 0 && s_argc > 2) {
        rc = bth_phone_scenario(s_argv[2]) == 0 ? 0 : 1;
    } else if (strcmp(mode, "hp") == 0) {
        if (bt_ctrl_cmds_eff(bt_ctrl_cmds_lookup(0x0401u)) != BTC_FWD) {
            bth_log("hp: this binary refuses the headphones rows (run test_bt_host_hp)\n");
            rc = 2;
        } else {
            rc = bth_hp_scenario() == 0 ? 0 : 1;
        }
    } else if (strcmp(mode, "hps") == 0 && s_argc > 2) {
        if (bt_ctrl_cmds_eff(bt_ctrl_cmds_lookup(0x0401u)) != BTC_FWD) {
            bth_log("hps: this binary refuses the headphones rows (run test_bt_host_hp)\n");
            rc = 2;
        } else {
            rc = bth_headphones_scenario(s_argv[2]) == 0 ? 0 : 1;
        }
    } else if (strcmp(mode, "hpgated") == 0 && s_argc > 2) {
        if (bt_ctrl_cmds_eff(bt_ctrl_cmds_lookup(0x0401u)) == BTC_FWD) {
            bth_log("hpgated: this binary forwards the headphones rows (run test_bt_host)\n");
            rc = 2;
        } else {
            rc = bth_headphones_gated(s_argv[2]) == 0 ? 0 : 1;
        }
    } else if (strcmp(mode, "cycles") == 0 && s_argc > 2) {
        scenario_cycles(&base, atoi(s_argv[2]));
        rc = g_fail ? 1 : 0;
    } else {
        scenario_fixed_queue_slot();
        if (g_fail == 0) {
            scenario_alarm_preempt_revalidate(&base);
        }
        if (g_fail == 0) {
            scenario_deinit_hcif_handoff_oom(&base);
        }
        if (g_fail == 0) {
            scenario_bta_sys_double_free(&base);
        }
        if (g_fail == 0) {
            scenario_config_parse_and_shrink(&base);
        }
        if (g_fail == 0) {
            scenario_short_acl_unknown_handle(&base);
            scenario_reconnect_queues();
        }
        if (g_fail == 0) {
            scenario_enable_gap_disable(&base);
        }
        if (g_fail == 0) {
            scenario_noack_zero_credits(&base);
        }
        if (g_fail == 0) {
            scenario_cycles(&base, (strcmp(mode, "all") == 0 && s_argc > 2) ? atoi(s_argv[2]) : 200);
        }
        bth_log("test_bt_host: %d checks, %d failures\n", g_checks, g_fail);
        rc = g_fail ? 1 : 0;
    }
    fflush(stdout);
    fake_rom_shutdown();
    exit(rc);
}
