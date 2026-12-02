/*
 * Copyright (c) 2026 Greg Grunschel
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_bt_profile

#include <errno.h>
#include <stdio.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/usb.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if IS_ENABLED(CONFIG_ZMK_DISPLAY) && IS_ENABLED(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM)
#include <lvgl.h>
#include <zmk/display.h>
#include <zmk/events/endpoint_changed.h>
#include <output_status.h>
#endif

/* ZMK starts open advertising as soon as the active profile drops and leaves
 * it running. A computer that cannot reach the keyboard retries that
 * advertisement until it abandons the saved key. Stay quiet while USB is
 * enumerated, and advertise again when the cable is gone or the active
 * profile key is pressed. update_advertising() will not start an
 * advertisement it still considers running, so a stop has to clear
 * advertising_status. That global lives in ZMK app/src/ble.c and
 * ZMK_ADV_NONE is 0. */
extern int update_advertising(void);
extern int advertising_status;

#define SOFLE_ADV_NONE 0
/* Long enough for ZMK's own advertising work to finish first. */
#define SOFLE_ADV_SYNC_DELAY_MS 300

static bool usb_hid_ready;
K_MUTEX_DEFINE(bt_profile_lock);

static void prefer_output_for_cable(void) {
    enum zmk_transport transport =
        usb_hid_ready ? ZMK_TRANSPORT_USB : ZMK_TRANSPORT_BLE;
    zmk_endpoint_set_preferred_transport(transport);
}

#if IS_ENABLED(CONFIG_ZMK_DISPLAY) && IS_ENABLED(CONFIG_ZMK_DISPLAY_STATUS_SCREEN_CUSTOM)
static lv_obj_t *sofle_output_label;

struct sofle_output_state {
    char text[20];
};

static struct sofle_output_state sofle_output_get_state(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    struct sofle_output_state state = {0};
    struct zmk_endpoint_instance selected = zmk_endpoint_get_selected();
    enum zmk_transport transport = selected.transport;
    bool live = transport != ZMK_TRANSPORT_NONE;

    if (!live) {
        transport = zmk_endpoint_get_preferred_transport();
    }

    if (transport == ZMK_TRANSPORT_USB) {
        if (live) {
            snprintf(state.text, sizeof(state.text), "%s", LV_SYMBOL_USB);
        } else {
            snprintf(state.text, sizeof(state.text), "%s %s", LV_SYMBOL_USB, LV_SYMBOL_CLOSE);
        }
        return state;
    }

    if (transport != ZMK_TRANSPORT_BLE) {
        snprintf(state.text, sizeof(state.text), "%s", LV_SYMBOL_CLOSE);
        return state;
    }

    /* A disconnected endpoint is the none transport, whose profile index is
     * always 0. Use the active profile so slots other than the first one
     * do not draw as profile 1 while they reconnect. */
    int number = zmk_ble_active_profile_index() + 1;
    if (selected.transport == ZMK_TRANSPORT_BLE) {
        number = selected.ble.profile_index + 1;
    }

    const char *mark = LV_SYMBOL_SETTINGS;
    if (!zmk_ble_active_profile_is_open()) {
        mark = zmk_ble_active_profile_is_connected() ? LV_SYMBOL_OK : LV_SYMBOL_CLOSE;
    }
    snprintf(state.text, sizeof(state.text), "%s %d %s", LV_SYMBOL_WIFI, number, mark);
    return state;
}

static void sofle_output_update(struct sofle_output_state state) {
    if (sofle_output_label == NULL) {
        return;
    }
    lv_label_set_text(sofle_output_label, state.text);
}

ZMK_DISPLAY_WIDGET_LISTENER(sofle_output, struct sofle_output_state, sofle_output_update,
                            sofle_output_get_state)
ZMK_SUBSCRIPTION(sofle_output, zmk_endpoint_changed);
ZMK_SUBSCRIPTION(sofle_output, zmk_ble_active_profile_changed);
ZMK_SUBSCRIPTION(sofle_output, zmk_usb_conn_state_changed);

int sofle_output_status_init(lv_obj_t *parent) {
    sofle_output_label = lv_label_create(parent);
    sofle_output_init();
    return 0;
}

lv_obj_t *sofle_output_status_obj(void) { return sofle_output_label; }

static void refresh_output_icon(void) {
    if (zmk_display_is_initialized()) {
        sofle_output_cb(NULL);
    }
}
#else
static void refresh_output_icon(void) {}
#endif

static atomic_t force_adv_restart;

static void schedule_adv_sync(void);

static void stop_host_advertising(void) {
    int err = bt_le_adv_stop();
    if (err && err != -EALREADY) {
        LOG_WRN("Could not stop advertising (%d)", err);
        return;
    }
    advertising_status = SOFLE_ADV_NONE;
}

static void sync_host_advertising(struct k_work *work) {
    ARG_UNUSED(work);
    bool force = atomic_clear(&force_adv_restart);

    k_mutex_lock(&bt_profile_lock, K_FOREVER);
    bool usb = usb_hid_ready;
    k_mutex_unlock(&bt_profile_lock);

    if (zmk_ble_active_profile_is_connected()) {
        return;
    }

    if (usb) {
        stop_host_advertising();
        LOG_INF("Suppressed advertising for profile %d while USB is connected",
                zmk_ble_active_profile_index());
        refresh_output_icon();
        return;
    }

    /* Adjust-1 while already selected is the wake button. ZMK ignores that
     * key, and it also will not restart an advertisement it thinks is running. */
    if (force) {
        stop_host_advertising();
    }

    int err = update_advertising();
    if (err) {
        LOG_WRN("Advertising update failed (%d)", err);
        return;
    }
    LOG_INF("Advertising profile %d", zmk_ble_active_profile_index());
    refresh_output_icon();
}

K_WORK_DELAYABLE_DEFINE(sync_adv_work, sync_host_advertising);

static void schedule_adv_sync(void) {
    k_work_reschedule(&sync_adv_work, K_MSEC(SOFLE_ADV_SYNC_DELAY_MS));
}

static void boot_prefer_output(struct k_work *work) {
    ARG_UNUSED(work);
    k_mutex_lock(&bt_profile_lock, K_FOREVER);
    usb_hid_ready = zmk_usb_is_hid_ready();
    prefer_output_for_cable();
    k_mutex_unlock(&bt_profile_lock);
    schedule_adv_sync();
    refresh_output_icon();
}

K_WORK_DELAYABLE_DEFINE(boot_pref_work, boot_prefer_output);

static int usb_output_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    bool ready = zmk_usb_is_hid_ready();

    k_mutex_lock(&bt_profile_lock, K_FOREVER);
    bool changed = ready != usb_hid_ready;
    if (changed) {
        usb_hid_ready = ready;
        prefer_output_for_cable();
    }
    k_mutex_unlock(&bt_profile_lock);

    if (changed) {
        schedule_adv_sync();
    }
    refresh_output_icon();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(bt_profile_usb, usb_output_listener);
ZMK_SUBSCRIPTION(bt_profile_usb, zmk_usb_conn_state_changed);

static int ble_profile_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    /* Profile selection starts advertising immediately, including while the
     * cable is enumerated. The sync work stops that after ZMK has finished. */
    schedule_adv_sync();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(bt_profile_ble, ble_profile_listener);
ZMK_SUBSCRIPTION(bt_profile_ble, zmk_ble_active_profile_changed);

static void sofle_bt_connected(struct bt_conn *conn, uint8_t err) {
    ARG_UNUSED(conn);
    ARG_UNUSED(err);
    schedule_adv_sync();
}

static void sofle_bt_disconnected(struct bt_conn *conn, uint8_t reason) {
    ARG_UNUSED(conn);
    ARG_UNUSED(reason);
    schedule_adv_sync();
}

static struct bt_conn_cb sofle_conn_cb = {
    .connected = sofle_bt_connected,
    .disconnected = sofle_bt_disconnected,
};

static int bt_profile_init(void) {
    usb_hid_ready = zmk_usb_is_hid_ready();
    int err = bt_conn_cb_register(&sofle_conn_cb);
    if (err) {
        LOG_ERR("Could not register Bluetooth connection callbacks (%d)", err);
    }
    /* Settings load can restore a saved USB preference after this init. */
    k_work_schedule(&boot_pref_work, K_MSEC(1500));
    return 0;
}

SYS_INIT(bt_profile_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

static int on_bt_profile_pressed(struct zmk_behavior_binding *binding,
                                 struct zmk_behavior_binding_event event) {
    ARG_UNUSED(event);
    uint32_t index = binding->param1;

    if (index >= ZMK_BLE_PROFILE_COUNT) {
        LOG_ERR("Bluetooth profile %u is outside 0..%d", index, ZMK_BLE_PROFILE_COUNT - 1);
        return -EINVAL;
    }

    int err = 0;

    k_mutex_lock(&bt_profile_lock, K_FOREVER);
    if (!usb_hid_ready) {
        zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_BLE);
    }

    if ((uint8_t)index != zmk_ble_active_profile_index()) {
        err = zmk_ble_prof_select(index);
    } else if (!usb_hid_ready && !zmk_ble_active_profile_is_connected()) {
        atomic_set(&force_adv_restart, 1);
    }
    k_mutex_unlock(&bt_profile_lock);

    schedule_adv_sync();
    refresh_output_icon();
    return err == 0 ? ZMK_BEHAVIOR_OPAQUE : err;
}

static int on_bt_profile_released(struct zmk_behavior_binding *binding,
                                  struct zmk_behavior_binding_event event) {
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api bt_profile_driver_api = {
    .locality = BEHAVIOR_LOCALITY_CENTRAL,
    .binding_pressed = on_bt_profile_pressed,
    .binding_released = on_bt_profile_released,
};

#define BT_PROFILE_INST(n)                                                                         \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL,                                \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &bt_profile_driver_api);

DT_INST_FOREACH_STATUS_OKAY(BT_PROFILE_INST)
