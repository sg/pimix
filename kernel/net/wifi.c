#include "net/wifi.h"
#include <errno.h>
#include <string.h>
#include "core/arch.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/uaccess.h"
#include "cyw43.h"
#include "cyw43_country.h"
#include "drivers/gpio.h"
#include "fs/dev.h"
#include "fs/vfs.h"
#include "hardware/gpio.h"
#include "hardware/timer.h"
#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"
#include "net/net.h"
#include "net/socket.h"
#include "pico/bootrom.h"
#include "pimix/abi.h"

// Longest wait for the radio between looks at whether it wants to be let sleep.
#define SLEEP_CHECK_MS 50
// where the boards made without a radio have their light, which is one of the radio's pins on the others
#define PLAIN_LED_PIN 25

static struct waitq wake = WAITQ_INIT(wake);
// the radio has asked for attention, or the driver has asked to be run
static volatile uint8_t pending;
static uint8_t working;
// the radio has been started, whether or not it answered
static uint8_t started;
static struct waitq starting = WAITQ_INIT(starting);

// Called from the interrupt for the processor's pins.
static void host_wake(void)
{
    if (!(gpio_get_irq_event_mask(CYW43_PIN_WL_HOST_WAKE) & GPIO_IRQ_LEVEL_HIGH))
        return;
    // the pin stays high until the radio has been read, so the interrupt is off until then
    gpio_set_irq_enabled(CYW43_PIN_WL_HOST_WAKE, GPIO_IRQ_LEVEL_HIGH, false);
    pending = 1;
    waitq_wake_all(&wake);
}

void cyw43_post_poll_hook(void)
{
    gpio_set_irq_enabled(CYW43_PIN_WL_HOST_WAKE, GPIO_IRQ_LEVEL_HIGH, true);
}

void cyw43_schedule_internal_poll_dispatch(void (*func)(void))
{
    (void)func;
    uint32_t state = irq_save();

    pending = 1;
    waitq_wake_all(&wake);
    irq_restore(state);
}

void cyw43_thread_enter(void)
{
    net_lock();
}

void cyw43_thread_exit(void)
{
    net_unlock();
}

// The caller holds the lock, so the radio's task cannot answer the radio; the caller does that
// itself and comes here between tries.
void cyw43_await_background_or_timeout_us(uint32_t timeout_us)
{
    uint32_t state = irq_save();

    if (!pending)
        waitq_sleep(&wake, MS_TO_TICKS((timeout_us + 999) / 1000));
    irq_restore(state);
}

void cyw43_delay_ms(uint32_t ms)
{
    if (ms >= 1000 / HZ)
        ksleep_ms(ms);
    else
        busy_wait_us(ms * 1000);
}

void cyw43_delay_us(uint32_t us)
{
    busy_wait_us(us);
}

void cyw43_hal_get_mac(int idx, uint8_t buf[6])
{
    (void)idx;
    memcpy(buf, cyw43_state.mac, 6);
}

// For a radio with no address of its own in its memory: one made from the processor's serial
// number, marked as an address no maker assigned.
void cyw43_hal_generate_laa_mac(int idx, uint8_t buf[6])
{
    (void)idx;
    uint32_t info[5] = { 0 };

    rom_get_sys_info(info, 5, SYS_INFO_CHIP_INFO);
    buf[0] = 0x02;
    buf[1] = (uint8_t)(info[2] >> 8);
    memcpy(buf + 2, &info[3], 4);
}

uint32_t storage_read_blocks(uint8_t *dest, uint32_t block_num, uint32_t num_blocks)
{
    (void)dest;
    (void)block_num;
    (void)num_blocks;
    return 0;
}

// Lets go of the radio's pins, which a board made without one has wired to other things.
static void no_radio(void)
{
    static const uint8_t used[] = { CYW43_PIN_WL_REG_ON, CYW43_PIN_WL_DATA_OUT, CYW43_PIN_WL_CLOCK };

    gpio_set_irq_enabled(CYW43_PIN_WL_HOST_WAKE, GPIO_IRQ_LEVEL_HIGH, false);
    for (unsigned i = 0; i < sizeof used; i++) {
        gpio_init(used[i]);
        gpio_disable_pulls(used[i]);
    }
    gpio_init(PLAIN_LED_PIN);
    gpio_set_dir(PLAIN_LED_PIN, GPIO_OUT);
}

static void radio_task(void *arg)
{
    (void)arg;

    net_lock();
    cyw43_init(&cyw43_state);
    gpio_other_pins(host_wake);
    cyw43_post_poll_hook();
    cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_STA, true, CYW43_COUNTRY_WORLDWIDE);

    // the driver marks the interface as up only if the radio took its firmware and answered
    working = (cyw43_state.itf_state >> CYW43_ITF_STA) & 1;
    if (!working)
        no_radio();
    net_unlock();
    started = 1;
    waitq_wake_all(&starting);
    // said only when it fails: a message here would land in the middle of whatever is on the
    // terminals, some seconds after the system has started
    if (!working)
        kprintf("wlan0: no radio was found\n");

    for (;;) {
        uint32_t state = irq_save();

        while (!pending) {
            // while it counts down to letting the radio sleep, the driver has to be run
            // even if nothing happens
            if (!cyw43_sleep)
                waitq_sleep(&wake, 0);
            else if (waitq_sleep(&wake, MS_TO_TICKS(SLEEP_CHECK_MS)) == -ETIMEDOUT)
                break;
        }
        irq_restore(state);

        net_lock();
        // cleared only now, so that a task that held the lock and was waiting for the radio's
        // answer did not sleep while the answer waited
        pending = 0;
        if (cyw43_poll) {
            if (cyw43_sleep > 0)
                cyw43_sleep--;
            cyw43_poll();
        }
        net_unlock();
    }
}

// Waits for the radio to have been started, which takes about a second from when the system
// starts; 0, or -EINTR.
static int wait_for_start(void)
{
    uint32_t state = irq_save();
    int woken = 0;

    while (!started && woken != -EINTR)
        woken = waitq_sleep_signal(&starting, 0);
    irq_restore(state);
    return woken == -EINTR ? -EINTR : 0;
}

// The networks the scan in progress has found so far, strongest first.
#define SCAN_MAX 24
static struct pimix_wifi_network found[SCAN_MAX];
static unsigned found_count;
static struct mutex one_at_a_time = MUTEX_INIT(one_at_a_time);
static char joined[PIMIX_WIFI_SSID_MAX + 1];

// Called by the driver, in the radio's task, for every answer to a scan.
static int scan_result(void *env, const cyw43_ev_scan_result_t *r)
{
    (void)env;
    struct pimix_wifi_network n = { .channel = (uint8_t)r->channel, .secure = r->auth_mode != 0, .rssi = r->rssi };
    unsigned at;

    if (!r->ssid_len || r->ssid_len > PIMIX_WIFI_SSID_MAX)
        return 0;
    memcpy(n.ssid, r->ssid, r->ssid_len);
    memcpy(n.bssid, r->bssid, 6);
    // a network is listed once, however many access points or answers it has
    for (at = 0; at < found_count; at++) {
        if (!strcmp(found[at].ssid, n.ssid)) {
            if (found[at].rssi >= n.rssi)
                return 0;
            memmove(&found[at], &found[at + 1], (found_count - at - 1) * sizeof found[0]);
            found_count--;
            break;
        }
    }
    for (at = 0; at < found_count && found[at].rssi >= n.rssi; at++)
        ;
    if (at == SCAN_MAX)
        return 0;
    if (found_count == SCAN_MAX)
        found_count--;
    memmove(&found[at + 1], &found[at], (found_count - at) * sizeof found[0]);
    found[at] = n;
    found_count++;
    return 0;
}

// Sleeps for a tenth of a second; -EINTR if a signal came for the caller.
static int pause_for_radio(void)
{
    static struct waitq nothing = WAITQ_INIT(nothing);
    uint32_t state = irq_save();
    int woken = waitq_sleep_signal(&nothing, HZ / 10);

    irq_restore(state);
    return woken == -EINTR ? -EINTR : 0;
}

static int scan(struct pimix_wifi_scan *want)
{
    cyw43_wifi_scan_options_t options = { 0 };
    int err;

    if (!user_writable(want, sizeof *want) ||
        (want->max && !user_writable(want->found, want->max * sizeof found[0])))
        return -EFAULT;
    found_count = 0;
    net_lock();
    err = cyw43_wifi_scan(&cyw43_state, &options, NULL, scan_result);
    net_unlock();
    if (err)
        return -EIO;
    // a scan of every channel takes a few seconds; the limit is for a radio that never says
    // it has finished
    for (int tenths = 0; cyw43_wifi_scan_active(&cyw43_state) && tenths < 150; tenths++) {
        if (pause_for_radio())
            return -EINTR;
    }
    want->count = found_count < want->max ? found_count : want->max;
    memcpy(want->found, found, want->count * sizeof found[0]);
    return 0;
}

static struct netif *wlan(void)
{
    return &cyw43_state.netif[CYW43_ITF_STA];
}

static uint8_t fixed_address;

static const char *join_failure(int err)
{
    switch (err) {
    case -ENOENT: return "it is not in range";
    case -EACCES: return "it does not accept the key";
    case -ECONNREFUSED: return "it refused";
    case -ETIMEDOUT: return "it gave no address in time";
    case -EINTR: return "the program that asked was interrupted";
    default: return "the radio failed";
    }
}

// Joins and waits for an address, and says on the console how that went, since at startup
// /etc/rc.network does it in the background with nobody to tell.
static int join(const struct pimix_wifi_join *want)
{
    static const uint32_t security[] = {
        [0] = CYW43_AUTH_WPA2_AES_PSK,
        [PIMIX_WIFI_WPA] = CYW43_AUTH_WPA_TKIP_PSK,
        [PIMIX_WIFI_WPA2] = CYW43_AUTH_WPA2_AES_PSK,
        [PIMIX_WIFI_WPA3] = CYW43_AUTH_WPA3_SAE_AES_PSK,
        [PIMIX_WIFI_WPA2_WPA] = CYW43_AUTH_WPA2_MIXED_PSK,
        [PIMIX_WIFI_WPA3_WPA2] = CYW43_AUTH_WPA3_WPA2_AES_PSK,
    };

    if (!user_readable(want, sizeof *want))
        return -EFAULT;

    size_t name = strnlen(want->ssid, sizeof want->ssid), key = strnlen(want->key, sizeof want->key);

    if (!name || name == sizeof want->ssid || key == sizeof want->key || want->security >= count_of(security))
        return -EINVAL;

    uint32_t how = key ? security[want->security] : CYW43_AUTH_OPEN;
    uint32_t end = sched_ticks() + MS_TO_TICKS(want->timeout_ms ? want->timeout_ms : 30000);
    int not_found = 0, err = 0, status = CYW43_LINK_DOWN, asked = 0;
    char shown[PIMIX_WIFI_SSID_MAX + 1];

    // a network's name can hold any bytes, and the console is not to be given control codes
    for (size_t i = 0; i < name; i++) {
        unsigned char c = (unsigned char)want->ssid[i];

        shown[i] = c < ' ' || c == 0x7f ? '?' : (char)c;
    }
    shown[name] = 0;
    kprintf("wlan0: joining \"%s\"\n", shown);

    while (!err) {
        if (!asked) {
            net_lock();
            err = cyw43_wifi_join(&cyw43_state, name, (const uint8_t *)want->ssid, key, (const uint8_t *)want->key,
                                  how, NULL, CYW43_CHANNEL_NONE)
                      ? -EIO : 0;
            net_unlock();
            asked = 1;
            continue;
        }
        net_lock();
        status = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        net_unlock();
        if (status == CYW43_LINK_UP)
            break;
        if (status == CYW43_LINK_BADAUTH) {
            err = -EACCES;
        } else if (status == CYW43_LINK_NONET && ++not_found >= 3) {
            // a network can be missed by one look for it, but hardly by three
            err = -ENOENT;
        } else if (status == CYW43_LINK_NONET) {
            asked = 0;
        } else if (status == CYW43_LINK_FAIL) {
            err = -ECONNREFUSED;
        } else if ((int32_t)(end - sched_ticks()) <= 0) {
            err = -ETIMEDOUT;
        } else {
            err = pause_for_radio();
        }
    }
    if (err) {
        net_lock();
        cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
        net_unlock();
        joined[0] = '\0';
        kprintf("wlan0: \"%s\" was not joined: %s\n", shown, join_failure(err));
        return err;
    }
    memcpy(joined, want->ssid, name + 1);

    char address[IP4ADDR_STRLEN_MAX];

    net_lock();
    ip4addr_ntoa_r(netif_ip4_addr(wlan()), address, sizeof address);
    net_unlock();
    kprintf("wlan0: joined \"%s\", address %s %s\n", shown, address, fixed_address ? "set by hand" : "from DHCP");
    return 0;
}

static int status(struct pimix_wifi_status *st)
{
    int link;

    if (!user_writable(st, sizeof *st))
        return -EFAULT;
    memset(st, 0, sizeof *st);
    if (!working) {
        st->state = -1;
        return 0;
    }
    net_lock();
    link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    st->state = link == CYW43_LINK_UP ? PIMIX_WIFI_UP
                : link == CYW43_LINK_NOIP ? PIMIX_WIFI_NO_IP
                : link == CYW43_LINK_JOIN ? PIMIX_WIFI_JOINING : PIMIX_WIFI_DOWN;
    if (st->state != PIMIX_WIFI_DOWN) {
        memcpy(st->ssid, joined, sizeof st->ssid);
        cyw43_wifi_get_rssi(&cyw43_state, &st->rssi);
    }
    memcpy(st->mac, cyw43_state.mac, 6);
    net_unlock();
    return 0;
}

static int get_addresses(struct pimix_net_if *a)
{
    if (!user_writable(a, sizeof *a))
        return -EFAULT;
    net_lock();
    a->addr = ip4_addr_get_u32(netif_ip4_addr(wlan()));
    a->mask = ip4_addr_get_u32(netif_ip4_netmask(wlan()));
    a->gateway = ip4_addr_get_u32(netif_ip4_gw(wlan()));
    for (unsigned i = 0; i < 2; i++)
        a->dns[i] = ip4_addr_get_u32(ip_2_ip4(dns_getserver((u8_t)i)));
    a->dhcp = !fixed_address;
    net_unlock();
    return 0;
}

static int set_addresses(const struct pimix_net_if *a)
{
    if (!user_readable(a, sizeof *a))
        return -EFAULT;
    net_lock();
    if (a->dhcp) {
        if (fixed_address) {
            netif_set_addr(wlan(), IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
            dhcp_start(wlan());
        }
    } else {
        ip4_addr_t addr = { a->addr }, mask = { a->mask }, gateway = { a->gateway };

        dhcp_release_and_stop(wlan());
        netif_set_addr(wlan(), &addr, &mask, &gateway);
        for (unsigned i = 0; i < 2; i++) {
            ip_addr_t dns = IPADDR4_INIT(a->dns[i]);

            dns_setserver((u8_t)i, &dns);
        }
    }
    fixed_address = !a->dhcp;
    net_unlock();
    return 0;
}

static int wlan_ioctl(struct file *f, unsigned long request, void *arg)
{
    int err = wait_for_start();

    if (err)
        return err;
    // anyone may look; changing anything takes a file opened for writing, which is root's to open
    if ((request == PIMIX_WIFI_JOIN || request == PIMIX_WIFI_LEAVE || request == PIMIX_NET_SETIF) &&
        (f->flags & PIMIX_O_ACCMODE) == PIMIX_O_RDONLY)
        return -EPERM;
    if (request == PIMIX_WIFI_STATUS)
        return status(arg);
    if (!working)
        return -ENODEV;
    switch (request) {
    case PIMIX_WIFI_SCAN:
    case PIMIX_WIFI_JOIN:
        // these take seconds, and the driver keeps one scan's or one join's state
        mutex_lock(&one_at_a_time);
        err = request == PIMIX_WIFI_SCAN ? scan(arg) : join(arg);
        mutex_unlock(&one_at_a_time);
        return err;
    case PIMIX_WIFI_LEAVE:
        net_lock();
        err = cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA) ? -EIO : 0;
        net_unlock();
        joined[0] = '\0';
        return err;
    case PIMIX_NET_GETIF:
        return get_addresses(arg);
    case PIMIX_NET_SETIF:
        return set_addresses(arg);
    default:
        return -ENOTTY;
    }
}

static const struct file_ops wlan_ops = { .ioctl = wlan_ioctl };

// The light on the processor's board is wired to the radio, if there is one, and not to the processor.
static uint8_t led_on;

static long led_read(struct file *f, void *buf, size_t n)
{
    return dev_read_text(f, buf, n, led_on ? "1\n" : "0\n");
}

static long led_write(struct file *f, const void *buf, size_t n)
{
    (void)f;
    const char *text = buf;
    int err = wait_for_start();

    if (err)
        return err;
    if (!n || (text[0] != '0' && text[0] != '1'))
        return -EINVAL;
    if (working) {
        net_lock();
        err = cyw43_gpio_set(&cyw43_state, CYW43_WL_GPIO_LED_PIN, text[0] == '1');
        net_unlock();
        if (err)
            return -EIO;
    } else {
        gpio_put(PLAIN_LED_PIN, text[0] == '1');
    }
    led_on = text[0] == '1';
    return (long)n;
}

static const struct file_ops led_ops = { .read = led_read, .write = led_write };

void net_init(void)
{
    tcpip_init(NULL, NULL);
    if (sock_proc_init())
        kprintf("net: no room in /proc for the connections\n");
    dev_register("wlan0", &wlan_ops, 0644, NULL);
    dev_register("led", &led_ops, 0664, NULL);
    if (!kthread_create("radio", radio_task, NULL, PRIO_KERNEL, KSTACK_SIZE))
        kprintf("wlan0: no memory for the radio's task\n");
}
