#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN

#define COBJMACROS
#include <windows.h>
#include <setupapi.h>
#include <devpkey.h>
#include <dbt.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <shellapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

#define DEV_HEADSET   0  // HyperX Cloud Stinger 2 Wireless (03F0:0D93)
#define DEV_MOUSE     1  // Logitech G305 (046D:C53F)
#define DEV_KEYBOARD  2  // AULA F75 (3554:FA09)
#define DEV_COUNT     3

#define STYLE_RING    0
#define STYLE_BAR     1
#define STYLE_PERCENT 2

#define STATE_OK          0
#define STATE_DISCONNECTED 1
#define STATE_UNAVAILABLE  2
#define STATE_CHARGING     3
#define STATE_DISABLED     4

#define TRAY_MSG_BASE    (WM_APP + 200)
#define TRAY_ICON_BASE   4100
#define TIMER_HOVER_ID   5001

#define CMD_OPEN_DASH    6001
#define CMD_OPEN_STATS   6002
#define CMD_OPEN_SET     6003
#define CMD_REFRESH_NOW  6004
#define CMD_EXIT_APP     6099

#define ACTION_NONE      0
#define ACTION_SHOW_DASH 1
#define ACTION_SHOW_STAT 2
#define ACTION_SHOW_SET  3
#define ACTION_REFRESH   4
#define ACTION_EXIT      5

#define FRAME_LEN        20
#define HEADSET_MIN_AUTO_MS   60000ULL
#define HEADSET_MIN_FORCE_MS   8000ULL

// Bluetooth battery device property: DEVPKEY_Device_BatteryPercentage
// {104EA319-6EE2-4701-BD47-8DDBF425BBE5}, pid 2
static const DEVPROPKEY PKEY_BT_BATTERY = {
    { 0x104EA319, 0x6EE2, 0x4701, { 0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5 } }, 2
};

// HID device interface class GUID for WM_DEVICECHANGE arrival/removal events
static const GUID GUID_DEVINTF_HID = {
    0x4D1E55B2, 0xF16F, 0x11CF, { 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 }
};

// ---------------------------------------------------------------------------
// Shared State (strict lock discipline, zero allocations on hot path)
// ---------------------------------------------------------------------------

typedef struct {
    // Raw HID capture (decoded in pure BloodLang protocol.blood)
    uint8_t  rx[FRAME_LEN];
    int32_t  rx_len;      // >= 0 bytes read, -1 missing, -2 timeout/asleep, -3 open err, -4 disabled, -5 pending
    int32_t  bt_percent;  // -1 if no Bluetooth battery reported, else 0..100
    int64_t  timestamp_s; // Unix seconds of last successful read
    wchar_t  last_err[96];

    // Tray indicator state & render cache
    int32_t  visible;
    int32_t  added;
    int32_t  last_style;
    int32_t  last_pct;
    int32_t  last_chg;
    int32_t  last_state;
    uint32_t last_accent;
    uint32_t last_icon_rgb;
    int32_t  last_dark;
    HICON    hicon;
    wchar_t  tooltip[128];
} DevSlot;

static CRITICAL_SECTION g_lock;
static volatile LONG g_initialized = 0;
static volatile LONG g_running = 0;
static volatile LONG g_snapshot_gen = 0;
static volatile LONG g_pending_action = ACTION_NONE;
static volatile LONG g_force_mask = 0;
static volatile LONG g_poll_interval_ms = 60000;
static volatile LONG g_dev_enabled[DEV_COUNT] = { 1, 1, 1 };

static volatile LONG g_hover_dev = -1;
static volatile LONG g_hover_x = 0;
static volatile LONG g_hover_y = 0;
static int32_t g_tray_order[DEV_COUNT] = { 0, 1, 2 };
static volatile LONG g_need_reorder = 0;

static HWND g_tray_hwnd = NULL;
static HWND g_strip_hwnd = NULL;
static HWND g_main_hwnd = NULL;
static HWND g_overlay_hwnd = NULL;
static HANDLE g_tray_thread = NULL;
static HANDLE g_hid_thread = NULL;
static HANDLE g_hid_wake_ev = NULL;
static HDEVNOTIFY g_dev_notify = NULL;

static RECT g_last_strip_rect = { 0, 0, 0, 0 };
static int32_t g_strip_item_left[DEV_COUNT] = { 0, 0, 0 };
static int32_t g_strip_item_right[DEV_COUNT] = { 0, 0, 0 };
static int32_t g_strip_item_dev[DEV_COUNT] = { 0, 1, 2 };
static int32_t g_strip_item_count = 0;
static int32_t g_strip_hover_dev = -1;
static int32_t g_strip_dirty = 1;
static int32_t g_strip_active = 0;
static ULONGLONG g_strip_hover_ms = 0;
static int32_t g_strip_hover_cand = -1;

// Theme & taskbar position state synced from BloodLang
static int32_t  g_strip_pos_code      = 0;        // 0=NearTray, 1=Center, 2=Left
static int32_t  g_strip_offset_px     = 0;
static int32_t  g_strip_offset_y      = 0;
static int32_t  g_strip_gap_px        = 6;
static int32_t  g_strip_icon_size     = 40;
static int32_t  g_strip_icon_style    = 0;        // 0=Modern, 1=New, 2=Old
static int32_t  g_strip_corner_radius = 8;
static int32_t  g_strip_flags         = 0;        // bit0=backing, bit1=bar_under_pct, bit2=glow, bit3=locked
static RECT     g_last_tb_rect        = { 0, 0, 0, 0 };
static RECT     g_last_nt_rect        = { 0, 0, 0, 0 };
static UINT     g_msg_taskbar_created = 0;
static uint32_t g_zorder_tick         = 0;
static UINT     g_last_strip_dpi      = 0;
static uint64_t g_game_last_sig       = 0;
static int32_t  g_drag_active         = 0;
static int32_t  g_drag_start_x        = 0;
static int32_t  g_drag_start_off      = 0;
static int32_t  g_hotkeys_enabled     = 1;
static int32_t  g_hotkeys_registered  = 0;
static HWND     g_game_hwnd           = NULL;
static uint32_t g_strip_bg_rgb        = 0x161114;
static uint32_t g_strip_hover_rgb     = 0x1E161A;
static uint32_t g_strip_border_rgb    = 0x3F2B32;
static uint32_t g_strip_shadow_rgb    = 0x080607;
static uint32_t g_strip_text_rgb      = 0xF5ECEF;
static uint32_t g_strip_track_rgb     = 0x3F4148;
static int32_t  g_anchor_added        = 0;
static int32_t  g_last_fallback_mode  = -1;

// Inline CoreAudio GUIDs (avoids linking uuid.lib)
static const CLSID BM_CLSID_MMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E }
};
static const IID BM_IID_IMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 }
};
static const IID BM_IID_IAudioEndpointVolume = {
    0x5CDF2C82, 0x841E, 0x4546, { 0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A }
};

#define TRAY_ANCHOR_ID   4199
#define TRAY_ANCHOR_MSG  (WM_APP + 210)
#define ACTION_THEME_BASE  20
#define ACTION_POS_BASE    30
#define ACTION_STYLE_BASE  40
#define ACTION_ISTYLE_BASE  50
#define ACTION_ICOLOR_BASE  60
#define ACTION_H_COLOR_BASE 70
#define ACTION_M_COLOR_BASE 80
#define ACTION_K_COLOR_BASE 90
#define ACTION_HK_DASH      101
#define ACTION_HK_REFRESH   102
#define ACTION_HK_OVERLAY   103
#define ACTION_STRIP_DRAG   104
#define ACTION_HK_MIC       105
#define HK_ID_DASH          7001
#define HK_ID_REFRESH       7002
#define HK_ID_OVERLAY       7003
#define HK_ID_MIC           7004
#define CMD_THEME_BASE   6100
#define CMD_POS_BASE     6200
#define CMD_STYLE_BASE   6300
#define CMD_ISTYLE_BASE  6400
#define CMD_ICOLOR_BASE  6500
#define CMD_HCOL_BASE    6600
#define CMD_MCOL_BASE    6700
#define CMD_KCOL_BASE    6800

static DevSlot g_slots[DEV_COUNT];
static ULONGLONG g_last_headset_ms = 0;
static ULONGLONG g_last_hover_move_ms = 0;
static int32_t g_hover_candidate = -1;
static int32_t g_last_hover_rect_valid = 0;
static RECT g_last_hover_rect;

// Logitech HID++ 2.0 discovery cache
static uint8_t  g_g305_dev_idx = 0x01;
static uint8_t  g_g305_feat_idx = 0;
static uint16_t g_g305_feat_id = 0;

static void render_taskbar_strip(void);
static void update_strip_placement(void);
static int get_tray_icon_px(void);
void bm_window_show(uint64_t hwnd_val);

static void utf8_to_wide(const uint8_t *src, size_t len, wchar_t *dst, size_t dst_cch) {
    if (!dst || dst_cch == 0) return;
    dst[0] = L'\0';
    if (!src || len == 0) return;
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, dst, (int)(dst_cch - 1));
    if (n > 0) dst[n] = L'\0';
}

static int64_t now_unix_s(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli;
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    // Windows epoch (1601-01-01) to Unix epoch (1970-01-01) in 100ns ticks
    const uint64_t EPOCH_DIFF = 116444736000000000ULL;
    if (uli.QuadPart < EPOCH_DIFF) return 0;
    return (int64_t)((uli.QuadPart - EPOCH_DIFF) / 10000000ULL);
}

// ---------------------------------------------------------------------------
// Overlapped HID & Bluetooth Transport
// ---------------------------------------------------------------------------

static int find_hid_path(
    uint16_t vid, uint16_t pid,
    uint16_t usage_page, uint16_t usage,
    wchar_t *out_path, size_t out_cch
) {
    GUID hid_guid;
    HidD_GetHidGuid(&hid_guid);

    HDEVINFO info = SetupDiGetClassDevsW(
        &hid_guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
    );
    if (info == INVALID_HANDLE_VALUE) return 0;

    SP_DEVICE_INTERFACE_DATA if_data;
    memset(&if_data, 0, sizeof(if_data));
    if_data.cbSize = sizeof(if_data);

    int found = 0;
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(info, NULL, &hid_guid, i, &if_data); i++) {
        DWORD req = 0;
        SetupDiGetDeviceInterfaceDetailW(info, &if_data, NULL, 0, &req, NULL);
        if (req < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;

        SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail =
            (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)HeapAlloc(GetProcessHeap(), 0, req);
        if (!detail) continue;
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (SetupDiGetDeviceInterfaceDetailW(info, &if_data, detail, req, &req, NULL)) {
            HANDLE h = CreateFileW(
                detail->DevicePath, 0,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                NULL, OPEN_EXISTING, 0, NULL
            );
            if (h != INVALID_HANDLE_VALUE) {
                HIDD_ATTRIBUTES attrs;
                attrs.Size = sizeof(attrs);
                if (HidD_GetAttributes(h, &attrs) &&
                    attrs.VendorID == vid &&
                    attrs.ProductID == pid) {
                    PHIDP_PREPARSED_DATA ppd = NULL;
                    if (HidD_GetPreparsedData(h, &ppd)) {
                        HIDP_CAPS caps;
                        if (HidP_GetCaps(ppd, &caps) == HIDP_STATUS_SUCCESS &&
                            caps.UsagePage == usage_page &&
                            caps.Usage == usage) {
                            wcsncpy_s(out_path, out_cch, detail->DevicePath, _TRUNCATE);
                            found = 1;
                        }
                        HidD_FreePreparsedData(ppd);
                    }
                }
                CloseHandle(h);
            }
        }
        HeapFree(GetProcessHeap(), 0, detail);
        if (found) break;
    }

    SetupDiDestroyDeviceInfoList(info);
    return found;
}

static int32_t find_bt_battery_by_name(const wchar_t *needle) {
    HDEVINFO info = SetupDiGetClassDevsW(NULL, L"BTHENUM", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (info == INVALID_HANDLE_VALUE) {
        info = SetupDiGetClassDevsW(NULL, L"BTHLE", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
        if (info == INVALID_HANDLE_VALUE) return -1;
    }

    SP_DEVINFO_DATA dev_data;
    memset(&dev_data, 0, sizeof(dev_data));
    dev_data.cbSize = sizeof(dev_data);
    int32_t found_pct = -1;

    for (DWORD i = 0; SetupDiEnumDeviceInfo(info, i, &dev_data); i++) {
        wchar_t friendly[256];
        DWORD reg_type = 0, req = 0;
        memset(friendly, 0, sizeof(friendly));
        if (!SetupDiGetDeviceRegistryPropertyW(
                info, &dev_data, SPDRP_FRIENDLYNAME, &reg_type,
                (PBYTE)friendly, sizeof(friendly), &req)) {
            continue;
        }
        if (wcsstr(friendly, needle) == NULL) continue;

        DEVPROPTYPE prop_type = 0;
        uint8_t bat = 0;
        if (SetupDiGetDevicePropertyW(
                info, &dev_data, &PKEY_BT_BATTERY, &prop_type,
                &bat, sizeof(bat), &req, 0) &&
            prop_type == DEVPROP_TYPE_BYTE && bat <= 100) {
            found_pct = (int32_t)bat;
            break;
        }
    }

    SetupDiDestroyDeviceInfoList(info);
    return found_pct;
}

static int hid_transact_handle(
    HANDLE h,
    const uint8_t *tx, DWORD tx_len,
    uint8_t *rx, DWORD rx_len,
    DWORD timeout_ms,
    int match_prefix_len
) {
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ev) return -3;

    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = ev;

    DWORD written = 0;
    BOOL wok = WriteFile(h, tx, tx_len, &written, &ov);
    if (!wok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ev, timeout_ms) != WAIT_OBJECT_0 ||
            !GetOverlappedResult(h, &ov, &written, FALSE)) {
            CancelIo(h);
            CloseHandle(ev);
            return -2;
        }
    } else if (!wok) {
        CloseHandle(ev);
        return -2;
    }

    ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < timeout_ms) {
        ResetEvent(ev);
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = ev;
        DWORD nread = 0;
        ULONGLONG elapsed = GetTickCount64() - start;
        DWORD rem = (elapsed < timeout_ms) ? (DWORD)(timeout_ms - elapsed) : 50;
        if (rem < 50) rem = 50;

        BOOL rok = ReadFile(h, rx, rx_len, &nread, &ov);
        if (!rok && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ev, rem) != WAIT_OBJECT_0 ||
                !GetOverlappedResult(h, &ov, &nread, FALSE)) {
                CancelIo(h);
                CloseHandle(ev);
                return -2;
            }
        } else if (!rok) {
            CloseHandle(ev);
            return -2;
        }

        if (nread >= (DWORD)match_prefix_len) {
            int ok = 1;
            for (int i = 0; i < match_prefix_len; i++) {
                if (rx[i] != tx[i]) { ok = 0; break; }
            }
            if (ok) {
                CloseHandle(ev);
                return (int)nread;
            }
        }
    }

    CloseHandle(ev);
    return -2;
}

static int hid_exchange_path(
    const wchar_t *path,
    const uint8_t *tx, DWORD tx_len,
    uint8_t *rx, DWORD rx_len,
    DWORD timeout_ms,
    int match_prefix_len
) {
    HANDLE h = CreateFileW(
        path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL
    );
    if (h == INVALID_HANDLE_VALUE) return -3;
    int rc = hid_transact_handle(h, tx, tx_len, rx, rx_len, timeout_ms, match_prefix_len);
    CloseHandle(h);
    return rc;
}

// ---------------------------------------------------------------------------
// Raw Device Probes (store raw frames for pure BloodLang protocol decoding!)
// ---------------------------------------------------------------------------

static void record_slot(int32_t dev_id, const uint8_t *rx, int32_t rx_len, int32_t bt_pct, const wchar_t *err) {
    int64_t ts = now_unix_s();
    EnterCriticalSection(&g_lock);
    if (rx && rx_len > 0) {
        int cp = rx_len > FRAME_LEN ? FRAME_LEN : rx_len;
        memcpy(g_slots[dev_id].rx, rx, (size_t)cp);
        if (cp < FRAME_LEN) memset(g_slots[dev_id].rx + cp, 0, (size_t)(FRAME_LEN - cp));
        g_slots[dev_id].timestamp_s = ts;
    } else if (bt_pct >= 0) {
        g_slots[dev_id].timestamp_s = ts;
    }
    g_slots[dev_id].rx_len = rx_len;
    g_slots[dev_id].bt_percent = bt_pct;
    wcsncpy_s(g_slots[dev_id].last_err, 96, err ? err : L"", _TRUNCATE);
    LeaveCriticalSection(&g_lock);
    InterlockedIncrement(&g_snapshot_gen);
}

static void probe_hyperx_raw(void) {
    wchar_t path[512];
    if (!find_hid_path(0x03F0, 0x0D93, 0xFF90, 0x0303, path, 512)) {
        int32_t bt = find_bt_battery_by_name(L"HyperX");
        record_slot(DEV_HEADSET, NULL, -1, bt, bt >= 0 ? L"" : L"USB receiver 03F0:0D93 not found");
        return;
    }

    uint8_t tx[FRAME_LEN];
    uint8_t rx[FRAME_LEN];
    memset(tx, 0, sizeof(tx));
    memset(rx, 0, sizeof(rx));
    tx[0] = 0x06; tx[1] = 0xFF; tx[2] = 0xBB; tx[3] = 0x02;

    int n = hid_exchange_path(path, tx, FRAME_LEN, rx, FRAME_LEN, 850, 3);
    if (n < 8) {
        record_slot(DEV_HEADSET, NULL, n, -1, L"Headset asleep or out of range");
        return;
    }

    // Also query charging byte (cmd 0x03) and pack into rx[18] (sentinel rx[19]=0xA1)
    uint8_t tx_c[FRAME_LEN], rx_c[FRAME_LEN];
    memset(tx_c, 0, sizeof(tx_c));
    memset(rx_c, 0, sizeof(rx_c));
    tx_c[0] = 0x06; tx_c[1] = 0xFF; tx_c[2] = 0xBB; tx_c[3] = 0x03;
    int nc = hid_exchange_path(path, tx_c, FRAME_LEN, rx_c, FRAME_LEN, 500, 4);
    if (nc >= 5) {
        rx[18] = rx_c[4];
        rx[19] = 0xA1;
    } else {
        rx[18] = 0;
        rx[19] = 0;
    }
    record_slot(DEV_HEADSET, rx, FRAME_LEN, -1, L"");
}

static void probe_g305_raw(void) {
    wchar_t path[512];
    if (!find_hid_path(0x046D, 0xC53F, 0xFF00, 0x0002, path, 512)) {
        record_slot(DEV_MOUSE, NULL, -1, -1, L"LIGHTSPEED receiver 046D:C53F not found");
        return;
    }

    HANDLE h = CreateFileW(
        path, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL
    );
    if (h == INVALID_HANDLE_VALUE) {
        record_slot(DEV_MOUSE, NULL, -3, -1, L"Could not open LIGHTSPEED HID interface");
        return;
    }

    uint8_t tx[FRAME_LEN], rx[FRAME_LEN];

    // Discover battery feature index (0x1000 Battery Status, fallback 0x1004 Unified Battery)
    if (g_g305_feat_idx == 0) {
        for (uint8_t slot = 1; slot <= 6 && g_g305_feat_idx == 0; slot++) {
            memset(tx, 0, sizeof(tx));
            tx[0] = 0x11; tx[1] = slot; tx[2] = 0x00; tx[3] = 0x0F;
            tx[4] = 0x10; tx[5] = 0x00;
            if (hid_transact_handle(h, tx, FRAME_LEN, rx, FRAME_LEN, 350, 3) >= 6 && rx[4] != 0) {
                g_g305_dev_idx = slot;
                g_g305_feat_idx = rx[4];
                g_g305_feat_id = 0x1000;
                break;
            }
            tx[4] = 0x10; tx[5] = 0x04;
            if (hid_transact_handle(h, tx, FRAME_LEN, rx, FRAME_LEN, 350, 3) >= 6 && rx[4] != 0) {
                g_g305_dev_idx = slot;
                g_g305_feat_idx = rx[4];
                g_g305_feat_id = 0x1004;
                break;
            }
        }
    }

    if (g_g305_feat_idx == 0) {
        CloseHandle(h);
        record_slot(DEV_MOUSE, NULL, -2, -1, L"Mouse asleep or HID++ battery feature missing");
        return;
    }

    memset(tx, 0, sizeof(tx));
    memset(rx, 0, sizeof(rx));
    tx[0] = 0x11;
    tx[1] = g_g305_dev_idx;
    tx[2] = g_g305_feat_idx;
    tx[3] = (g_g305_feat_id == 0x1004) ? 0x1F : 0x0F;

    int n = hid_transact_handle(h, tx, FRAME_LEN, rx, FRAME_LEN, 750, 3);
    CloseHandle(h);

    if (n < 7 || rx[2] == 0xFF || rx[2] == 0x8F) {
        if (n >= 7) g_g305_feat_idx = 0;
        record_slot(DEV_MOUSE, NULL, -2, -1, L"Mouse asleep or did not reply");
        return;
    }

    // Tag rx[18..19] with feature ID so BloodLang decodes 0x1000 vs 0x1004 accurately
    rx[18] = (uint8_t)(g_g305_feat_id & 0xFF);
    rx[19] = (uint8_t)((g_g305_feat_id >> 8) & 0xFF);
    record_slot(DEV_MOUSE, rx, FRAME_LEN, -1, L"");
}

static void probe_aula_raw(void) {
    wchar_t path[512];
    if (!find_hid_path(0x3554, 0xFA09, 0xFF02, 0x0002, path, 512)) {
        int32_t bt = find_bt_battery_by_name(L"AULA");
        if (bt < 0) bt = find_bt_battery_by_name(L"F75");
        record_slot(DEV_KEYBOARD, NULL, -1, bt, bt >= 0 ? L"" : L"USB receiver 3554:FA09 not found");
        return;
    }

    uint8_t tx[FRAME_LEN];
    uint8_t rx[FRAME_LEN];
    memset(tx, 0, sizeof(tx));
    memset(rx, 0, sizeof(rx));
    tx[0] = 0x13; tx[1] = 0x4A;

    int n = hid_exchange_path(path, tx, FRAME_LEN, rx, FRAME_LEN, 850, 2);
    if (n < 7) {
        int32_t bt = find_bt_battery_by_name(L"AULA");
        if (bt < 0) bt = find_bt_battery_by_name(L"F75");
        record_slot(DEV_KEYBOARD, NULL, n, bt, bt >= 0 ? L"" : L"Keyboard asleep or firmware did not reply");
        return;
    }

    record_slot(DEV_KEYBOARD, rx, n > FRAME_LEN ? FRAME_LEN : n, -1, L"");
}

// ---------------------------------------------------------------------------
// 4x Supersampled Anti-Aliased Tray Icon Renderer (128x128 -> 32x32 ARGB)
// Three styles: Ring, Bar, Percentage — each with distinct hardware icon!
// ---------------------------------------------------------------------------

static COLORREF rgb_from_u32(uint32_t c) {
    return RGB((c >> 16) & 0xFFu, (c >> 8) & 0xFFu, c & 0xFFu);
}

static void draw_silhouette_scaled(
    HDC dc, int32_t dev_id,
    int cx, int cy, int box_px,
    COLORREF fg, COLORREF bg, COLORREF accent
) {
    float s = (float)box_px / 96.0f;
    #define SX(dx) (cx + (int)((dx) * s))
    #define SY(dy) (cy + (int)((dy) * s))

    int pen_w = (int)(9.0f * s);
    if (pen_w < 6) pen_w = 6;
    HPEN fg_pn = CreatePen(PS_SOLID, pen_w, fg);
    HBRUSH fg_br = CreateSolidBrush(fg);
    HBRUSH bg_br = CreateSolidBrush(bg);
    HBRUSH acc_br = CreateSolidBrush(accent);
    HPEN thin_pn = CreatePen(PS_SOLID, (int)(4.0f * s) < 2 ? 2 : (int)(4.0f * s), bg);

    if (dev_id == DEV_HEADSET) {
        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        HGDIOBJ op = SelectObject(dc, fg_pn);
        Arc(dc, SX(-34), SY(-34), SX(34), SY(26), SX(34), SY(2), SX(-34), SY(2));

        SelectObject(dc, fg_br);
        SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, SX(-42), SY(-8), SX(-22), SY(28), (int)(12 * s), (int)(12 * s));
        RoundRect(dc, SX(22),  SY(-8), SX(42),  SY(28), (int)(12 * s), (int)(12 * s));

        SelectObject(dc, acc_br);
        RoundRect(dc, SX(-26), SY(-4), SX(-18), SY(24), (int)(5 * s), (int)(5 * s));
        RoundRect(dc, SX(18),  SY(-4), SX(26),  SY(24), (int)(5 * s), (int)(5 * s));

        HPEN mic_pn = CreatePen(PS_SOLID, (int)(5.0f * s) < 3 ? 3 : (int)(5.0f * s), accent);
        SelectObject(dc, mic_pn);
        MoveToEx(dc, SX(-32), SY(24), NULL);
        LineTo(dc, SX(-8), SY(34));
        SelectObject(dc, op);
        SelectObject(dc, ob);
        DeleteObject(mic_pn);
    } else if (dev_id == DEV_MOUSE) {
        HGDIOBJ ob = SelectObject(dc, fg_br);
        HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, SX(-24), SY(-36), SX(24), SY(34), (int)(42 * s), (int)(42 * s));

        SelectObject(dc, thin_pn);
        MoveToEx(dc, SX(-24), SY(-8), NULL);
        LineTo(dc, SX(24), SY(-8));
        MoveToEx(dc, SX(0), SY(-36), NULL);
        LineTo(dc, SX(0), SY(-8));

        SelectObject(dc, acc_br);
        SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, SX(-5), SY(-28), SX(5), SY(-11), (int)(8 * s), (int)(8 * s));
        RoundRect(dc, SX(-4), SY(6), SX(4), SY(15), (int)(8 * s), (int)(8 * s));

        SelectObject(dc, op);
        SelectObject(dc, ob);
    } else {
        // 75% mechanical keyboard silhouette
        HGDIOBJ ob = SelectObject(dc, fg_br);
        HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, SX(-46), SY(-26), SX(46), SY(24), (int)(12 * s), (int)(12 * s));

        SelectObject(dc, bg_br);
        for (int c = 0; c < 6; c++) {
            int dx = -39 + c * 14;
            RoundRect(dc, SX(dx), SY(-18), SX(dx + 10), SY(-9), (int)(3 * s), (int)(3 * s));
        }
        for (int c = 0; c < 5; c++) {
            int dx = -35 + c * 15;
            RoundRect(dc, SX(dx), SY(-5), SX(dx + 11), SY(4), (int)(3 * s), (int)(3 * s));
        }
        SelectObject(dc, acc_br);
        RoundRect(dc, SX(-39), SY(8), SX(-24), SY(17), (int)(3 * s), (int)(3 * s));
        SelectObject(dc, bg_br);
        RoundRect(dc, SX(-20), SY(8), SX(20), SY(17), (int)(3 * s), (int)(3 * s));
        SelectObject(dc, acc_br);
        RoundRect(dc, SX(24), SY(8), SX(39), SY(17), (int)(3 * s), (int)(3 * s));

        SelectObject(dc, op);
        SelectObject(dc, ob);
    }

    DeleteObject(fg_pn);
    DeleteObject(fg_br);
    DeleteObject(bg_br);
    DeleteObject(acc_br);
    DeleteObject(thin_pn);
    #undef SX
    #undef SY
}

static int get_tray_icon_px(void) {
    // Match exact DPI-scaled Windows taskbar small-icon metric (16@100%, 20@125%, 24@150%, 32@200%)
    int px = 0;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        typedef UINT (WINAPI *GetDpiForSystemFn)(void);
        typedef int (WINAPI *GetSystemMetricsForDpiFn)(int, UINT);
        GetDpiForSystemFn pGetDpi = (GetDpiForSystemFn)(void *)GetProcAddress(user32, "GetDpiForSystem");
        GetSystemMetricsForDpiFn pMetrics = (GetSystemMetricsForDpiFn)(void *)GetProcAddress(user32, "GetSystemMetricsForDpi");
        if (pGetDpi && pMetrics) {
            UINT dpi = pGetDpi();
            if (dpi >= 96) {
                px = pMetrics(SM_CXSMICON, dpi);
            }
        }
    }
    if (px <= 0) px = GetSystemMetrics(SM_CXSMICON);
    if (px < 16) px = 16;
    if (px > 64) px = 64;
    return px;
}

static int get_window_icon_px(void) {
    int px = GetSystemMetrics(SM_CXICON);
    if (px < 32) px = 32;
    if (px > 128) px = 128;
    return px;
}

static HICON render_icon_ssaa_sized(
    int32_t dev_id, int32_t style, int32_t pct, int32_t chg,
    uint32_t accent_u32, uint32_t icon_u32, int32_t dark_bg,
    int out_px
) {
    const int SS = 4;
    const int LO = out_px;
    const int HI = LO * SS; // exact 4x supersample matched to target DPI pixels!

    HDC screen = GetDC(NULL);
    HDC dc = CreateCompatibleDC(screen);

    BITMAPINFO bmi_hi;
    memset(&bmi_hi, 0, sizeof(bmi_hi));
    bmi_hi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi_hi.bmiHeader.biWidth = HI;
    bmi_hi.bmiHeader.biHeight = -HI;
    bmi_hi.bmiHeader.biPlanes = 1;
    bmi_hi.bmiHeader.biBitCount = 32;
    bmi_hi.bmiHeader.biCompression = BI_RGB;

    uint32_t *hi_bits = NULL;
    HBITMAP bmp_hi = CreateDIBSection(dc, &bmi_hi, DIB_RGB_COLORS, (void **)&hi_bits, NULL, 0);
    HBITMAP old_hi = (HBITMAP)SelectObject(dc, bmp_hi);
    memset(hi_bits, 0, (size_t)(HI * HI * 4));

    // Helper macros scale coordinates cleanly from normalized 0..128 design space to full-bleed 0..HI
    #define PX(v) ((int)(((float)(v) * (float)HI) / 128.0f + 0.5f))
    #define PW(v) (PX(v) < 2 ? 2 : PX(v))

    COLORREF accent = rgb_from_u32(accent_u32);
    COLORREF fg_sil = rgb_from_u32(icon_u32);
    COLORREF bg = dark_bg ? RGB(17, 21, 29) : RGB(246, 248, 252);
    COLORREF track = dark_bg ? RGB(49, 58, 76) : RGB(203, 213, 225);

    // FULL-BLEED base fills 100% of the taskbar icon slot edge-to-edge (zero dead padding!)
    HBRUSH base_br = CreateSolidBrush(bg);
    HGDIOBJ ob = SelectObject(dc, base_br);
    HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
    if (style == STYLE_RING) {
        Ellipse(dc, 0, 0, HI, HI);
    } else {
        RoundRect(dc, 0, 0, HI, HI, PX(22), PX(22));
    }
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(base_br);

    if (style == STYLE_RING) {
        // Edge-hugging full-diameter battery ring
        int ring_w = PW(15);
        int inset = ring_w / 2 + 1;
        HPEN tr_pn = CreatePen(PS_SOLID, ring_w, track);
        ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        op = SelectObject(dc, tr_pn);
        Ellipse(dc, inset, inset, HI - inset, HI - inset);
        SelectObject(dc, op);
        DeleteObject(tr_pn);

        if (pct > 0) {
            HPEN ac_pn = CreatePen(PS_SOLID, ring_w, accent);
            op = SelectObject(dc, ac_pn);
            if (pct >= 100) {
                Ellipse(dc, inset, inset, HI - inset, HI - inset);
            } else {
                const float PI = 3.14159265f;
                float a_start = -PI * 0.5f;
                float a_end = a_start + (2.0f * PI * (float)pct / 100.0f);
                float r = (float)(HI / 2 - inset);
                int x_end = HI / 2 + (int)(__builtin_cosf(a_end) * r);
                int y_end = HI / 2 + (int)(__builtin_sinf(a_end) * r);
                Arc(dc, inset, inset, HI - inset, HI - inset, x_end, y_end, HI / 2, inset);
            }
            SelectObject(dc, op);
            DeleteObject(ac_pn);
        }
        SelectObject(dc, ob);

        // Bold centered hardware silhouette scaled cleanly inside full-bleed ring
        draw_silhouette_scaled(dc, dev_id, HI / 2, HI / 2 + PX(1), (int)((float)HI * 0.66f), fg_sil, bg, accent);

        if (chg) {
            HBRUSH ch_br = CreateSolidBrush(RGB(56, 189, 248));
            ob = SelectObject(dc, ch_br);
            op = SelectObject(dc, GetStockObject(NULL_PEN));
            Ellipse(dc, PX(94), PX(4), PX(124), PX(34));
            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(ch_br);
        }
    } else if (style == STYLE_BAR) {
        // Full-bleed frame with crisp subtle rim
        HPEN bd_pn = CreatePen(PS_SOLID, PW(4), dark_bg ? RGB(54, 64, 84) : RGB(190, 200, 216));
        ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        op = SelectObject(dc, bd_pn);
        RoundRect(dc, 1, 1, HI - 1, HI - 1, PX(22), PX(22));
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(bd_pn);

        // Large unmistakable upper silhouette
        draw_silhouette_scaled(dc, dev_id, HI / 2, PX(42), (int)((float)HI * 0.72f), fg_sil, bg, accent);

        // Full-width thick bottom battery bar + nub
        HBRUSH tr_br = CreateSolidBrush(track);
        ob = SelectObject(dc, tr_br);
        op = SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, PX(8), PX(82), PX(112), PX(118), PX(10), PX(10));
        RoundRect(dc, PX(113), PX(92), PX(122), PX(108), PX(4), PX(4));
        DeleteObject(tr_br);

        if (pct > 0) {
            int max_w = PX(96);
            int w = (max_w * pct) / 100;
            if (w < PX(10)) w = PX(10);
            HBRUSH ac_br = CreateSolidBrush(accent);
            SelectObject(dc, ac_br);
            RoundRect(dc, PX(12), PX(86), PX(12) + w, PX(114), PX(6), PX(6));
            DeleteObject(ac_br);
        }
        SelectObject(dc, ob);
        SelectObject(dc, op);
    } else {
        // STYLE_PERCENT: edge-to-edge bold badge + device silhouette + crisp max-size digits
        HPEN bd_pn = CreatePen(PS_SOLID, PW(7), accent);
        ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        op = SelectObject(dc, bd_pn);
        RoundRect(dc, PW(3), PW(3), HI - PW(3), HI - PW(3), PX(20), PX(20));
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(bd_pn);

        // Crisp upper hardware silhouette
        draw_silhouette_scaled(dc, dev_id, HI / 2, PX(34), (int)((float)HI * 0.62f), fg_sil, bg, accent);

        // High-contrast lower pill plate filling full width
        HBRUSH pill_br = CreateSolidBrush(dark_bg ? RGB(8, 10, 15) : RGB(255, 255, 255));
        ob = SelectObject(dc, pill_br);
        op = SelectObject(dc, GetStockObject(NULL_PEN));
        RoundRect(dc, PX(6), PX(58), HI - PX(6), HI - PX(6), PX(14), PX(14));
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(pill_br);

        wchar_t txt[8];
        if (pct < 0) wcscpy_s(txt, 8, L"--");
        else if (pct >= 100) wcscpy_s(txt, 8, L"100");
        else swprintf_s(txt, 8, L"%d", pct);

        int fh = (pct >= 100) ? PX(54) : PX(64);
        HFONT font = CreateFontW(
            -fh, 0, 0, 0, FW_HEAVY, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI"
        );
        HGDIOBJ of = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, chg ? RGB(56, 189, 248) : (dark_bg ? RGB(255, 255, 255) : RGB(15, 23, 42)));
        RECT tr = { PX(2), PX(56), HI - PX(2), HI - PX(4) };
        DrawTextW(dc, txt, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, of);
        DeleteObject(font);
    }

    // Full-bleed SDF rounded-corner alpha mask (edge sits right at 0..HI!)
    const float half = (float)HI * 0.5f;
    const float rad = (style == STYLE_RING) ? (half - 0.5f) : ((float)HI * 0.16f);
    for (int y = 0; y < HI; y++) {
        float dy = (float)y + 0.5f - half;
        if (dy < 0.0f) dy = -dy;
        for (int x = 0; x < HI; x++) {
            float dx = (float)x + 0.5f - half;
            if (dx < 0.0f) dx = -dx;
            float dist;
            if (style == STYLE_RING) {
                dist = (float)__builtin_sqrtf(dx * dx + dy * dy) - rad;
            } else {
                float qx = dx - (half - rad); if (qx < 0.0f) qx = 0.0f;
                float qy = dy - (half - rad); if (qy < 0.0f) qy = 0.0f;
                dist = (float)__builtin_sqrtf(qx * qx + qy * qy) - rad;
            }
            uint32_t a = (dist <= -0.5f) ? 255u :
                         (dist >=  0.5f) ? 0u :
                         (uint32_t)((0.5f - dist) * 255.0f);
            hi_bits[y * HI + x] = (hi_bits[y * HI + x] & 0x00FFFFFFu) | (a << 24);
        }
    }

    // Exact 4x4 box-filter downsample HI -> LO (native Windows taskbar pixels!)
    BITMAPINFO bmi_lo;
    memset(&bmi_lo, 0, sizeof(bmi_lo));
    bmi_lo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi_lo.bmiHeader.biWidth = LO;
    bmi_lo.bmiHeader.biHeight = -LO;
    bmi_lo.bmiHeader.biPlanes = 1;
    bmi_lo.bmiHeader.biBitCount = 32;
    bmi_lo.bmiHeader.biCompression = BI_RGB;

    uint32_t *lo_bits = NULL;
    HBITMAP bmp_lo = CreateDIBSection(screen, &bmi_lo, DIB_RGB_COLORS, (void **)&lo_bits, NULL, 0);

    for (int y = 0; y < LO; y++) {
        for (int x = 0; x < LO; x++) {
            uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
            for (int sy = 0; sy < SS; sy++) {
                const uint32_t *row = &hi_bits[(y * SS + sy) * HI + x * SS];
                for (int sx = 0; sx < SS; sx++) {
                    uint32_t px = row[sx];
                    uint32_t a = (px >> 24) & 0xFFu;
                    sa += a;
                    sr += ((px >> 16) & 0xFFu) * a;
                    sg += ((px >> 8)  & 0xFFu) * a;
                    sb += (px & 0xFFu) * a;
                }
            }
            if (sa > 0) {
                lo_bits[y * LO + x] = ((sa / (SS * SS)) << 24) | ((sr / sa) << 16) | ((sg / sa) << 8) | (sb / sa);
            } else {
                lo_bits[y * LO + x] = 0;
            }
        }
    }

    HBITMAP mask_bmp = CreateBitmap(LO, LO, 1, 1, NULL);
    ICONINFO ii = { TRUE, 0, 0, mask_bmp, bmp_lo };
    HICON icon = CreateIconIndirect(&ii);

    #undef PX
    #undef PW

    SelectObject(dc, old_hi);
    DeleteObject(mask_bmp);
    DeleteObject(bmp_lo);
    DeleteObject(bmp_hi);
    DeleteDC(dc);
    ReleaseDC(NULL, screen);
    return icon;
}

static HICON render_tray_icon_ssaa(
    int32_t dev_id, int32_t style, int32_t pct, int32_t chg,
    uint32_t accent_u32, uint32_t icon_u32, int32_t dark_bg
) {
    return render_icon_ssaa_sized(
        dev_id, style, pct, chg, accent_u32, icon_u32, dark_bg, get_tray_icon_px()
    );
}

// ---------------------------------------------------------------------------
// Background HID Worker Thread (event-driven wake + unplug/replug aware)
// ---------------------------------------------------------------------------

static DWORD WINAPI hid_worker_proc(LPVOID param) {
    (void)param;
    while (InterlockedCompareExchange(&g_running, 1, 1) == 1) {
        LONG mask = InterlockedExchange(&g_force_mask, 0);
        ULONGLONG now = GetTickCount64();

        if (InterlockedCompareExchange(&g_dev_enabled[DEV_HEADSET], 1, 1)) {
            int forced = (mask & (1 << DEV_HEADSET)) != 0;
            ULONGLONG gap = forced ? HEADSET_MIN_FORCE_MS : HEADSET_MIN_AUTO_MS;
            if (g_last_headset_ms == 0 || (now - g_last_headset_ms) >= gap) {
                probe_hyperx_raw();
                g_last_headset_ms = GetTickCount64();
            }
        } else {
            record_slot(DEV_HEADSET, NULL, -4, -1, L"Monitoring paused");
        }

        if (InterlockedCompareExchange(&g_dev_enabled[DEV_MOUSE], 1, 1)) {
            probe_g305_raw();
        } else {
            record_slot(DEV_MOUSE, NULL, -4, -1, L"Monitoring paused");
        }

        if (InterlockedCompareExchange(&g_dev_enabled[DEV_KEYBOARD], 1, 1)) {
            probe_aula_raw();
        } else {
            record_slot(DEV_KEYBOARD, NULL, -4, -1, L"Monitoring paused");
        }

        if (InterlockedCompareExchange(&g_running, 1, 1) == 0) break;
        DWORD wait_ms = (DWORD)InterlockedCompareExchange(&g_poll_interval_ms, 0, 0);
        if (wait_ms < 10000) wait_ms = 10000;
        WaitForSingleObject(g_hid_wake_ev, wait_ms);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Tray Thread (independent icons, hover dwell detection, native menu)
// ---------------------------------------------------------------------------

static void remove_tray_icon(int32_t dev_id) {
    if (!g_tray_hwnd) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_tray_hwnd;
    nid.uID = TRAY_ICON_BASE + (UINT)dev_id;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    EnterCriticalSection(&g_lock);
    g_slots[dev_id].added = 0;
    LeaveCriticalSection(&g_lock);
}

static void push_tray_icon(int32_t dev_id) {
    if (!g_tray_hwnd || dev_id < 0 || dev_id >= DEV_COUNT) return;

    EnterCriticalSection(&g_lock);
    int32_t vis = g_slots[dev_id].visible;
    int32_t added = g_slots[dev_id].added;
    HICON cur = g_slots[dev_id].hicon;
    wchar_t tip[128];
    wcsncpy_s(tip, 128, g_slots[dev_id].tooltip, _TRUNCATE);
    LeaveCriticalSection(&g_lock);

    if (!vis) {
        if (added) remove_tray_icon(dev_id);
        return;
    }

    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_tray_hwnd;
    nid.uID = TRAY_ICON_BASE + (UINT)dev_id;
    nid.uFlags = NIF_MESSAGE | NIF_TIP | (cur ? NIF_ICON : 0);
    nid.uCallbackMessage = TRAY_MSG_BASE + (UINT)dev_id;
    nid.hIcon = cur;
    wcsncpy_s(nid.szTip, 128, tip, _TRUNCATE);

    if (!added) {
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            EnterCriticalSection(&g_lock);
            g_slots[dev_id].added = 1;
            LeaveCriticalSection(&g_lock);
        }
    } else {
        if (!Shell_NotifyIconW(NIM_MODIFY, &nid)) {
            if (Shell_NotifyIconW(NIM_ADD, &nid)) {
                EnterCriticalSection(&g_lock);
                g_slots[dev_id].added = 1;
                LeaveCriticalSection(&g_lock);
            }
        }
    }
}

static int get_icon_rect(int32_t dev_id, RECT *out_rc) {
    if (!g_tray_hwnd) return 0;
    NOTIFYICONIDENTIFIER nii;
    memset(&nii, 0, sizeof(nii));
    nii.cbSize = sizeof(nii);
    nii.hWnd = g_tray_hwnd;
    nii.uID = TRAY_ICON_BASE + (UINT)dev_id;
    return SUCCEEDED(Shell_NotifyIconGetRect(&nii, out_rc));
}

// ---------------------------------------------------------------------------
// Full-Taskbar-Height Battery Strip (like BatteryHub / Wireless-Device-Battery-Monitor)
// Layered WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE window docked
// directly on the empty space to the left of Windows' TrayNotifyWnd.
// ---------------------------------------------------------------------------

static void sync_tray_fallback_mode(void) {
    if (!g_tray_hwnd) return;
    int strip_on = g_strip_active;
    if (strip_on == g_last_fallback_mode) return;
    g_last_fallback_mode = strip_on;

    if (strip_on) {
        // Icon is on the taskbar strip — remove ALL duplicate per-device tray icons!
        for (int i = 0; i < DEV_COUNT; i++) {
            EnterCriticalSection(&g_lock);
            int was_added = g_slots[i].added;
            LeaveCriticalSection(&g_lock);
            if (was_added) remove_tray_icon(i);
        }
        // Keep zero tray clutter (remove anchor icon when strip is visible)
        if (g_anchor_added) {
            NOTIFYICONDATAW nid;
            memset(&nid, 0, sizeof(nid));
            nid.cbSize = sizeof(nid);
            nid.hWnd = g_tray_hwnd;
            nid.uID = TRAY_ANCHOR_ID;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            g_anchor_added = 0;
        }
    } else {
        // No strip visible (vertical taskbar or all devices offline): show ONE tiny app icon
        // so the user can always reopen the dashboard or receive alerts cleanly!
        for (int i = 0; i < DEV_COUNT; i++) {
            EnterCriticalSection(&g_lock);
            int was_added = g_slots[i].added;
            LeaveCriticalSection(&g_lock);
            if (was_added) remove_tray_icon(i);
        }
        if (!g_anchor_added) {
            HICON ico = render_tray_icon_ssaa(DEV_HEADSET, STYLE_RING, -1, 0, g_strip_text_rgb, g_strip_text_rgb, 1);
            NOTIFYICONDATAW nid;
            memset(&nid, 0, sizeof(nid));
            nid.cbSize = sizeof(nid);
            nid.hWnd = g_tray_hwnd;
            nid.uID = TRAY_ANCHOR_ID;
            nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            nid.uCallbackMessage = TRAY_ANCHOR_MSG;
            nid.hIcon = ico;
            wcscpy_s(nid.szTip, 128, L"Battery Monitor (click to open)");
            if (Shell_NotifyIconW(NIM_ADD, &nid)) {
                g_anchor_added = 1;
            }
            if (ico) DestroyIcon(ico);
        }
    }
}

static void open_context_menu_at(HWND owner, POINT pt) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, CMD_OPEN_DASH,   L"Open Dashboard");
    AppendMenuW(menu, MF_STRING, CMD_OPEN_STATS,  L"Battery History & Analytics");
    AppendMenuW(menu, MF_STRING, CMD_OPEN_SET,    L"Settings");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);

    HMENU style_sub = CreatePopupMenu();
    AppendMenuW(style_sub, MF_STRING, CMD_STYLE_BASE + 0, L"Ring (Icon only)");
    AppendMenuW(style_sub, MF_STRING, CMD_STYLE_BASE + 1, L"Bar (Icon only)");
    AppendMenuW(style_sub, MF_STRING, CMD_STYLE_BASE + 2, L"Percentage");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)style_sub, L"Layout");

    HMENU istyle_sub = CreatePopupMenu();
    AppendMenuW(istyle_sub, MF_STRING | (g_strip_icon_style == 0 ? MF_CHECKED : 0), CMD_ISTYLE_BASE + 0, L"Modern (Floating)");
    AppendMenuW(istyle_sub, MF_STRING | (g_strip_icon_style == 1 ? MF_CHECKED : 0), CMD_ISTYLE_BASE + 1, L"New (Bold Ring)");
    AppendMenuW(istyle_sub, MF_STRING | (g_strip_icon_style == 2 ? MF_CHECKED : 0), CMD_ISTYLE_BASE + 2, L"Old (Framed Tile)");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)istyle_sub, L"Icon Style");

    HMENU icolor_sub = CreatePopupMenu();
    const wchar_t *cn[8] = { L"Match Ring", L"White", L"Red", L"Cyan", L"Green", L"Amber", L"Violet", L"Gold" };
    HMENU h_sub = CreatePopupMenu();
    HMENU m_sub = CreatePopupMenu();
    HMENU k_sub = CreatePopupMenu();
    for (int i = 0; i < 8; i++) {
        AppendMenuW(h_sub, MF_STRING, CMD_HCOL_BASE + i, cn[i]);
        AppendMenuW(m_sub, MF_STRING, CMD_MCOL_BASE + i, cn[i]);
        AppendMenuW(k_sub, MF_STRING, CMD_KCOL_BASE + i, cn[i]);
    }
    AppendMenuW(icolor_sub, MF_POPUP, (UINT_PTR)h_sub, L"Headphones (HyperX)");
    AppendMenuW(icolor_sub, MF_POPUP, (UINT_PTR)m_sub, L"Mouse (Logitech G305)");
    AppendMenuW(icolor_sub, MF_POPUP, (UINT_PTR)k_sub, L"Keyboard (AULA F75)");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)icolor_sub, L"Icon Color");

    HMENU theme_sub = CreatePopupMenu();
    AppendMenuW(theme_sub, MF_STRING, CMD_THEME_BASE + 0, L"Blood");
    AppendMenuW(theme_sub, MF_STRING, CMD_THEME_BASE + 1, L"Gruvbox Material");
    AppendMenuW(theme_sub, MF_STRING, CMD_THEME_BASE + 2, L"Nord");
    AppendMenuW(theme_sub, MF_STRING, CMD_THEME_BASE + 3, L"Catppuccin");
    AppendMenuW(theme_sub, MF_STRING, CMD_THEME_BASE + 4, L"Tokyo Night");
    AppendMenuW(theme_sub, MF_STRING, CMD_THEME_BASE + 5, L"Rose Pine");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)theme_sub, L"Theme");

    HMENU pos_sub = CreatePopupMenu();
    AppendMenuW(pos_sub, MF_STRING | (g_strip_pos_code == 0 ? MF_CHECKED : 0), CMD_POS_BASE + 0, L"Near Tray (Right)");
    AppendMenuW(pos_sub, MF_STRING | (g_strip_pos_code == 1 ? MF_CHECKED : 0), CMD_POS_BASE + 1, L"Center");
    AppendMenuW(pos_sub, MF_STRING | (g_strip_pos_code == 2 ? MF_CHECKED : 0), CMD_POS_BASE + 2, L"Left");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)pos_sub, L"Taskbar Position");

    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, CMD_REFRESH_NOW, L"Refresh All Devices");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, CMD_EXIT_APP,    L"Exit");

    SetForegroundWindow(owner);
    int cmd = TrackPopupMenu(
        menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
        pt.x, pt.y, 0, owner, NULL
    );
    DestroyMenu(menu);

    if (cmd >= CMD_THEME_BASE && cmd < CMD_THEME_BASE + 6) {
        InterlockedExchange(&g_pending_action, ACTION_THEME_BASE + (cmd - CMD_THEME_BASE));
        return;
    }
    if (cmd >= CMD_ISTYLE_BASE && cmd < CMD_ISTYLE_BASE + 3) {
        InterlockedExchange(&g_pending_action, ACTION_ISTYLE_BASE + (cmd - CMD_ISTYLE_BASE));
        return;
    }
    if (cmd >= CMD_HCOL_BASE && cmd < CMD_HCOL_BASE + 8) {
        InterlockedExchange(&g_pending_action, ACTION_H_COLOR_BASE + (cmd - CMD_HCOL_BASE));
        return;
    }
    if (cmd >= CMD_MCOL_BASE && cmd < CMD_MCOL_BASE + 8) {
        InterlockedExchange(&g_pending_action, ACTION_M_COLOR_BASE + (cmd - CMD_MCOL_BASE));
        return;
    }
    if (cmd >= CMD_KCOL_BASE && cmd < CMD_KCOL_BASE + 8) {
        InterlockedExchange(&g_pending_action, ACTION_K_COLOR_BASE + (cmd - CMD_KCOL_BASE));
        return;
    }
    if (cmd >= CMD_POS_BASE && cmd < CMD_POS_BASE + 3) {
        InterlockedExchange(&g_pending_action, ACTION_POS_BASE + (cmd - CMD_POS_BASE));
        return;
    }
    if (cmd >= CMD_STYLE_BASE && cmd < CMD_STYLE_BASE + 3) {
        InterlockedExchange(&g_pending_action, ACTION_STYLE_BASE + (cmd - CMD_STYLE_BASE));
        return;
    }

    switch (cmd) {
        case CMD_OPEN_DASH:
            InterlockedExchange(&g_pending_action, ACTION_SHOW_DASH);
            if (g_main_hwnd) bm_window_show((uint64_t)(uintptr_t)g_main_hwnd);
            break;
        case CMD_OPEN_STATS:
            InterlockedExchange(&g_pending_action, ACTION_SHOW_STAT);
            if (g_main_hwnd) bm_window_show((uint64_t)(uintptr_t)g_main_hwnd);
            break;
        case CMD_OPEN_SET:
            InterlockedExchange(&g_pending_action, ACTION_SHOW_SET);
            if (g_main_hwnd) bm_window_show((uint64_t)(uintptr_t)g_main_hwnd);
            break;
        case CMD_REFRESH_NOW:
            InterlockedExchange(&g_force_mask, 7);
            if (g_hid_wake_ev) SetEvent(g_hid_wake_ev);
            InterlockedExchange(&g_pending_action, ACTION_REFRESH);
            break;
        case CMD_EXIT_APP:
            InterlockedExchange(&g_pending_action, ACTION_EXIT);
            break;
        default: break;
    }
}

static int strip_hit_test(int local_x) {
    for (int i = 0; i < g_strip_item_count; i++) {
        if (local_x >= g_strip_item_left[i] && local_x <= g_strip_item_right[i]) {
            return g_strip_item_dev[i];
        }
    }
    return -1;
}

static LRESULT CALLBACK strip_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_LBUTTONDOWN) {
        if ((g_strip_flags & 8) == 0 && (GetKeyState(VK_MENU) & 0x8000)) {
            g_drag_active = 1;
            POINT pt; GetCursorPos(&pt);
            g_drag_start_x = pt.x;
            g_drag_start_off = g_strip_offset_px;
            SetCapture(hwnd);
            return 0;
        }
    }
    if (msg == WM_MOUSEMOVE) {
        if (g_drag_active) {
            POINT pt; GetCursorPos(&pt);
            int dx = pt.x - g_drag_start_x;
            int next_off = (g_strip_pos_code == 0) ? (g_drag_start_off - dx) : (g_drag_start_off + dx);
            if (next_off < 0) next_off = 0;
            if (next_off > 600) next_off = 600;
            g_strip_offset_px = next_off;
            render_taskbar_strip();
            return 0;
        }
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        int dev = strip_hit_test(pt.x);
        if (dev != g_strip_hover_cand) {
            g_strip_hover_cand = dev;
            g_strip_hover_ms = GetTickCount64();
        }
        if (dev >= 0) {
            RECT wr;
            GetWindowRect(hwnd, &wr);
            int idx = -1;
            for (int i = 0; i < g_strip_item_count; i++) {
                if (g_strip_item_dev[i] == dev) { idx = i; break; }
            }
            if (idx >= 0) {
                int ax = wr.left + (g_strip_item_left[idx] + g_strip_item_right[idx]) / 2;
                int ay = wr.top;
                InterlockedExchange(&g_hover_x, ax);
                InterlockedExchange(&g_hover_y, ay);
            }
            int32_t cur = (int32_t)InterlockedCompareExchange(&g_hover_dev, 0, 0);
            if (cur >= 0 && cur != dev) {
                InterlockedExchange(&g_hover_dev, dev);
            }
        }
        if (dev != g_strip_hover_dev) {
            g_strip_hover_dev = dev;
            g_strip_dirty = 1;
            render_taskbar_strip();
        }
        return 0;
    }
    if (msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK) {
        if (g_drag_active) {
            g_drag_active = 0;
            ReleaseCapture();
            InterlockedExchange(&g_pending_action, ACTION_STRIP_DRAG);
            return 0;
        }
        InterlockedExchange(&g_hover_dev, -1);
        InterlockedExchange(&g_pending_action, ACTION_SHOW_DASH);
        if (g_main_hwnd) bm_window_show((uint64_t)(uintptr_t)g_main_hwnd);
        return 0;
    }
    if (msg == WM_RBUTTONUP || msg == WM_CONTEXTMENU) {
        InterlockedExchange(&g_hover_dev, -1);
        POINT pt; GetCursorPos(&pt);
        open_context_menu_at(hwnd, pt);
        return 0;
    }
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_DPICHANGED) {
        g_strip_dirty = 1;
        g_last_strip_dpi = 0;
        render_taskbar_strip();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// Exact Sub-Pixel SDF Renderer for Modern Floating Taskbar Rings
// Matches the clean transparent floating style: thin track ring, round-capped
// colored battery arc, hollow line-art Headphones / Mouse / Keyboard icons!
// ---------------------------------------------------------------------------

static inline float sdf_abs(float v) { return v < 0.0f ? -v : v; }
static inline float sdf_min(float a, float b) { return a < b ? a : b; }
static inline float sdf_max(float a, float b) { return a > b ? a : b; }
static inline float sdf_clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

static float sdf_round_box(float px, float py, float bx, float by, float r) {
    float qx = sdf_abs(px) - bx + r;
    float qy = sdf_abs(py) - by + r;
    float mx = sdf_max(qx, 0.0f);
    float my = sdf_max(qy, 0.0f);
    return __builtin_sqrtf(mx * mx + my * my) + sdf_min(sdf_max(qx, qy), 0.0f) - r;
}

static float sdf_segment(float px, float py, float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = (denom > 0.00001f) ? sdf_clamp01((pax * bax + pay * bay) / denom) : 0.0f;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return __builtin_sqrtf(dx * dx + dy * dy);
}

static float sdf_circle(float px, float py, float r) {
    return __builtin_sqrtf(px * px + py * py) - r;
}

static void blend_premul(uint32_t *dst, uint32_t rgb, float alpha) {
    if (alpha <= 0.002f) return;
    if (alpha > 1.0f) alpha = 1.0f;
    float sr = (float)((rgb >> 16) & 0xFFu);
    float sg = (float)((rgb >> 8) & 0xFFu);
    float sb = (float)(rgb & 0xFFu);

    uint32_t d = *dst;
    float da = (float)((d >> 24) & 0xFFu) / 255.0f;
    float dr = (float)((d >> 16) & 0xFFu);
    float dg = (float)((d >> 8) & 0xFFu);
    float db = (float)(d & 0xFFu);

    float out_a = alpha + da * (1.0f - alpha);
    float out_r = sr * alpha + dr * (1.0f - alpha);
    float out_g = sg * alpha + dg * (1.0f - alpha);
    float out_b = sb * alpha + db * (1.0f - alpha);

    uint32_t A = (uint32_t)(out_a * 255.0f + 0.5f); if (A > 255) A = 255;
    uint32_t R = (uint32_t)(out_r + 0.5f); if (R > 255) R = 255;
    uint32_t G = (uint32_t)(out_g + 0.5f); if (G > 255) G = 255;
    uint32_t B = (uint32_t)(out_b + 0.5f); if (B > 255) B = 255;
    *dst = (A << 24) | (R << 16) | (G << 8) | B;
}

// Renders our exact DETAILED hardware icons (Headphones w/ boom mic,
// Mouse w/ clipped seams + scroll wheel + DPI dot, 75% Keyboard w/ crisp keycaps)
// via pure mathematical Signed Distance Fields with 2x2 supersampling!
static void shade_detailed_device_sdf(
    float nx, float ny, int dev_id,
    float px_size,
    uint32_t icon_rgb, uint32_t accent_rgb,
    uint32_t *out_px
) {
    float aa = 0.85f * px_size;

    if (dev_id == DEV_HEADSET) {
        // 1. Slim crisp headband arch (upper semicircle, y <= 0.025)
        float d_arch = sdf_abs(sdf_circle(nx, ny - 0.015f, 0.145f)) - 0.021f;
        if (ny > 0.020f) d_arch = 1.0f;
        // Connect cleanly to earcup tops
        float d_ls = sdf_segment(nx, ny, -0.145f, 0.015f, -0.145f, 0.042f) - 0.019f;
        float d_rs = sdf_segment(nx, ny,  0.145f, 0.015f,  0.145f, 0.042f) - 0.019f;

        // 2. Plump left & right earcups
        float d_lc = sdf_round_box(nx + 0.148f, ny - 0.068f, 0.042f, 0.078f, 0.030f);
        float d_rc = sdf_round_box(nx - 0.148f, ny - 0.068f, 0.042f, 0.078f, 0.030f);

        // 3. Subtle inner ear-cushion groove (clean separation!)
        float d_lc_in = sdf_round_box(nx + 0.120f, ny - 0.068f, 0.011f, 0.056f, 0.008f);
        float d_rc_in = sdf_round_box(nx - 0.120f, ny - 0.068f, 0.011f, 0.056f, 0.008f);

        // 4. Clean slim boom microphone arm curving inward from left cup
        float d_mic = sdf_segment(nx, ny, -0.125f, 0.130f, -0.028f, 0.172f) - 0.013f;
        float d_tip = sdf_circle(nx + 0.022f, ny - 0.174f, 0.020f);

        float d_fg = sdf_min(sdf_min(d_arch, sdf_min(d_ls, d_rs)), sdf_min(d_lc, d_rc));
        d_fg = sdf_min(d_fg, sdf_min(d_mic, d_tip));

        // Carve out inner ear-cushion seam subtly so cups read clearly
        float d_cut = sdf_min(d_lc_in, d_rc_in);
        d_fg = sdf_max(d_fg, -d_cut);

        blend_premul(out_px, icon_rgb, sdf_clamp01((aa - d_fg) / (2.0f * aa)));
        // Accent glow on mic tip
        blend_premul(out_px, accent_rgb, sdf_clamp01((aa - d_tip) / (2.0f * aa)));
    } else if (dev_id == DEV_MOUSE) {
        // 1. Symmetric smooth rounded vertical mouse shell
        float d_body = sdf_round_box(nx, ny, 0.118f, 0.184f, 0.110f);
        float a_body = sdf_clamp01((aa - d_body) / (2.0f * aa));
        if (a_body > 0.002f) {
            blend_premul(out_px, icon_rgb, a_body);

            // 2. Cleanly CLIPPED interior seams (never poke outside the shell!)
            float d_hseam = sdf_segment(nx, ny, -0.120f, -0.026f, 0.120f, -0.026f) - 0.011f;
            float d_vseam = sdf_segment(nx, ny,  0.0f,   -0.190f, 0.0f,   -0.026f) - 0.011f;
            float d_seam  = sdf_max(sdf_min(d_hseam, d_vseam), d_body + 0.004f);

            // 3. Scroll wheel pill cutout + dark contrast recess
            float d_whl_slot = sdf_round_box(nx, ny + 0.098f, 0.024f, 0.048f, 0.018f);
            float d_cut = sdf_min(d_seam, d_whl_slot);
            float a_cut = sdf_clamp01((aa - d_cut) / (2.0f * aa)) * a_body;

            // Punch clean transparent/dark seam right into premultiplied pixel
            float keep = 1.0f - a_cut;
            uint32_t d = *out_px;
            uint32_t A = (uint32_t)(((d >> 24) & 0xFFu) * keep + 0.5f);
            uint32_t R = (uint32_t)(((d >> 16) & 0xFFu) * keep + 0.5f);
            uint32_t G = (uint32_t)(((d >> 8)  & 0xFFu) * keep + 0.5f);
            uint32_t B = (uint32_t)((d & 0xFFu) * keep + 0.5f);
            *out_px = (A << 24) | (R << 16) | (G << 8) | B;

            // Bright crisp scroll wheel bar & subtle DPI dot in accent/white contrast
            float d_whl = sdf_round_box(nx, ny + 0.098f, 0.013f, 0.036f, 0.011f);
            blend_premul(out_px, 0xF8FAFCu, sdf_clamp01((aa - d_whl) / (2.0f * aa)) * 0.90f);
            float d_dot = sdf_circle(nx, ny - 0.068f, 0.020f);
            blend_premul(out_px, 0x181A20u, sdf_clamp01((aa - d_dot) / (2.0f * aa)) * 0.65f);
        }
    } else {
        // 1. Crisp rounded 75% mechanical keyboard chassis
        float d_kb = sdf_round_box(nx, ny, 0.215f, 0.128f, 0.034f);
        float a_kb = sdf_clamp01((aa - d_kb) / (2.0f * aa));
        if (a_kb > 0.002f) {
            blend_premul(out_px, icon_rgb, a_kb);

            // 2. Cutout keycap matrix (row 1: 6 keys, row 2: 5 keys, row 3: mods + spacebar)
            float d_keys = 1.0f;
            for (int c = 0; c < 6; c++) {
                float kx = -0.155f + (float)c * 0.062f;
                d_keys = sdf_min(d_keys, sdf_round_box(nx - kx, ny + 0.062f, 0.020f, 0.020f, 0.007f));
            }
            for (int c = 0; c < 5; c++) {
                float kx = -0.132f + (float)c * 0.066f;
                d_keys = sdf_min(d_keys, sdf_round_box(nx - kx, ny + 0.002f, 0.022f, 0.020f, 0.007f));
            }
            // Wide spacebar cutout
            float d_sp = sdf_round_box(nx, ny - 0.058f, 0.088f, 0.020f, 0.007f);
            d_keys = sdf_min(d_keys, d_sp);

            // Left & right accent modifier keys
            float d_ml = sdf_round_box(nx + 0.145f, ny - 0.058f, 0.032f, 0.020f, 0.007f);
            float d_mr = sdf_round_box(nx - 0.145f, ny - 0.058f, 0.032f, 0.020f, 0.007f);
            float d_mods = sdf_min(d_ml, d_mr);

            float a_cut = sdf_clamp01((aa - d_keys) / (2.0f * aa)) * a_kb;
            float keep = 1.0f - a_cut;
            uint32_t d = *out_px;
            uint32_t A = (uint32_t)(((d >> 24) & 0xFFu) * keep + 0.5f);
            uint32_t R = (uint32_t)(((d >> 16) & 0xFFu) * keep + 0.5f);
            uint32_t G = (uint32_t)(((d >> 8)  & 0xFFu) * keep + 0.5f);
            uint32_t B = (uint32_t)((d & 0xFFu) * keep + 0.5f);
            *out_px = (A << 24) | (R << 16) | (G << 8) | B;

            // Paint crisp accent-colored bottom modifier keys!
            blend_premul(out_px, accent_rgb, sdf_clamp01((aa - d_mods) / (2.0f * aa)) * a_kb);
        }
    }
}

// Ensures Per-Monitor DPI v2 awareness so Windows never bitmap-stretches/blurs
// our layered taskbar strip on 125%/150% displays or after monitor/wake changes.
static void enable_dpi_aware_process(void) {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) return;
    typedef BOOL (WINAPI *SetProcDpiCtxFn)(HANDLE);
    SetProcDpiCtxFn pSet = (SetProcDpiCtxFn)(void *)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
    if (pSet) pSet((HANDLE)(intptr_t)-4); // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
}

static void enable_dpi_aware_thread(void) {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) return;
    typedef HANDLE (WINAPI *SetThrDpiCtxFn)(HANDLE);
    SetThrDpiCtxFn pSet = (SetThrDpiCtxFn)(void *)GetProcAddress(u32, "SetThreadDpiAwarenessContext");
    if (pSet) pSet((HANDLE)(intptr_t)-4); // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
}

static UINT get_hwnd_dpi_safe(HWND hw) {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef UINT (WINAPI *GetDpiForWinFn)(HWND);
        GetDpiForWinFn p = (GetDpiForWinFn)(void *)GetProcAddress(u32, "GetDpiForWindow");
        if (p && hw) {
            UINT d = p(hw);
            if (d >= 96) return d;
        }
    }
    return 96;
}

static void draw_status_badge_sdf(
    uint32_t *bits, int buf_w, int buf_h,
    int cx, int cy, int diam,
    int chg, int pct
) {
    if (!chg) return;
    int is_full = (pct >= 100);
    // Crisp BatteryHub corner badge (top-right of icon):
    // Sky-blue lightning bolt while charging, emerald checkmark when full!
    float r_badge = (float)diam * 0.165f;
    if (r_badge < 4.5f) r_badge = 4.5f;
    float bx = (float)cx + (float)diam * 0.31f;
    float by = (float)cy - (float)diam * 0.30f;
    uint32_t col = is_full ? 0x34D399u : 0x38BDF8u;

    int x0 = (int)(bx - r_badge - 2.0f); if (x0 < 0) x0 = 0;
    int x1 = (int)(bx + r_badge + 2.0f); if (x1 >= buf_w) x1 = buf_w - 1;
    int y0 = (int)(by - r_badge - 2.0f); if (y0 < 0) y0 = 0;
    int y1 = (int)(by + r_badge + 2.0f); if (y1 >= buf_h) y1 = buf_h - 1;

    float inv_r = 1.0f / r_badge;
    float aa = 0.65f * inv_r;

    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            float nx = ((float)x + 0.5f - bx) * inv_r;
            float ny = ((float)y + 0.5f - by) * inv_r;
            float d_disc = sdf_circle(nx, ny, 0.96f);
            if (d_disc > 1.2f * aa) continue;
            uint32_t *px = &bits[y * buf_w + x];
            // Dark rim for high contrast on any ring color or wallpaper
            blend_premul(px, 0x111318u, sdf_clamp01((aa - d_disc) / (2.0f * aa)) * 0.95f);
            // Colored inner disc
            float d_in = sdf_circle(nx, ny, 0.78f);
            blend_premul(px, col, sdf_clamp01((aa - d_in) / (2.0f * aa)));

            // White crisp glyph inside badge: checkmark when full, lightning bolt while charging
            float d_gl;
            if (is_full) {
                float s1 = sdf_segment(nx, ny, -0.34f, 0.04f, -0.08f, 0.30f) - 0.14f;
                float s2 = sdf_segment(nx, ny, -0.08f, 0.30f,  0.38f, -0.26f) - 0.14f;
                d_gl = sdf_min(s1, s2);
            } else {
                float s1 = sdf_segment(nx, ny,  0.14f, -0.44f, -0.24f,  0.04f) - 0.11f;
                float s2 = sdf_segment(nx, ny, -0.24f,  0.04f,  0.24f,  0.00f) - 0.10f;
                float s3 = sdf_segment(nx, ny,  0.24f,  0.00f, -0.14f,  0.46f) - 0.11f;
                d_gl = sdf_min(sdf_min(s1, s2), s3);
            }
            blend_premul(px, 0x0B0F17u, sdf_clamp01((aa - d_gl) / (2.0f * aa)));
        }
    }
}

static void draw_smooth_tile_sdf(
    uint32_t *bits, int buf_w, int buf_h,
    int cx, int cy, int diam,
    int dev_id, int pct, int chg, int style, int icon_style,
    uint32_t accent_rgb, uint32_t icon_rgb, uint32_t track_rgb, int hovered, int glow_on
) {
    float inv_d = 1.0f / (float)diam;
    // Tighter AA feather paired with 2x2 SSAA keeps small icons razor-sharp!
    float aa = 0.55f * inv_d;
    float R = 0.425f;
    float rw = (icon_style == 1) ? 0.058f : 0.046f; // New = bolder ring, Modern = crisp ring
    float sweep = (pct >= 100) ? 6.2831853f :
                  (pct <= 0)   ? 0.0f :
                                 (6.2831853f * (float)pct / 100.0f);
    float cap_sx = __builtin_sinf(sweep) * R;
    float cap_cy = -__builtin_cosf(sweep) * R;
    const float PI = 3.14159265f;

    int pad = glow_on ? 7 : 2;
    int x0 = cx - diam / 2 - pad; if (x0 < 0) x0 = 0;
    int x1 = cx + diam / 2 + pad; if (x1 > buf_w) x1 = buf_w;
    int y0 = cy - diam / 2 - pad; if (y0 < 0) y0 = 0;
    int y1 = cy + diam / 2 + pad; if (y1 > buf_h) y1 = buf_h;
    float r_skip_sq = (R + rw + (hovered ? 0.05f : 0.03f));
    r_skip_sq *= r_skip_sq;

    for (int y = y0; y < y1; y++) {
        float gy = ((float)(y - cy) + 0.5f) * inv_d;
        for (int x = x0; x < x1; x++) {
            float gx = ((float)(x - cx) + 0.5f) * inv_d;
            float dist_sq = gx * gx + gy * gy;
            uint32_t *px = &bits[y * buf_w + x];

            // Soft radial SDF glow halo (global or per-device)
            if (glow_on) {
                float dist_c = __builtin_sqrtf(dist_sq);
                float gr = (style == STYLE_RING) ? (R + rw) : 0.34f;
                float gd = sdf_abs(dist_c - gr);
                if (dist_c > gr - 0.08f && dist_c < gr + 0.20f) {
                    float t = 1.0f - sdf_clamp01(gd / 0.19f);
                    blend_premul(px, accent_rgb, t * t * 0.30f);
                }
            }
            // Fast-reject exterior pixels in Ring mode to cut SDF work ~50%
            if (style == STYLE_RING && dist_sq > r_skip_sq) continue;

            // 2x2 sub-pixel supersampling for glass-smooth, crisp circles & keycaps!
            uint32_t sum_a = 0, sum_r = 0, sum_g = 0, sum_b = 0;
            for (int sy = 0; sy < 2; sy++) {
                float ny = ((float)(y - cy) + 0.25f + 0.5f * (float)sy) * inv_d;
                for (int sx = 0; sx < 2; sx++) {
                    float nx = ((float)(x - cx) + 0.25f + 0.5f * (float)sx) * inv_d;
                    uint32_t sp = 0;

                    if (hovered && icon_style != 2) {
                        float d_disc = sdf_circle(nx, ny, R + rw + 0.015f);
                        blend_premul(&sp, 0xFFFFFFu, sdf_clamp01((aa - d_disc) / (2.0f * aa)) * 0.14f);
                    }

                    if (style == STYLE_BAR) {
                        shade_detailed_device_sdf(nx * 1.15f, (ny + 0.11f) * 1.15f, dev_id, inv_d * 1.15f, icon_rgb, accent_rgb, &sp);
                        float d_tr = sdf_round_box(nx, ny - 0.29f, 0.36f, 0.068f, 0.052f);
                        blend_premul(&sp, track_rgb, sdf_clamp01((aa - d_tr) / (2.0f * aa)));
                        if (pct > 0) {
                            float f = (float)pct / 100.0f; if (f > 1.0f) f = 1.0f;
                            float fw = 0.36f * f;
                            float fx = nx - (-0.36f + fw);
                            float d_fl = sdf_round_box(fx, ny - 0.29f, fw, 0.068f, 0.052f);
                            blend_premul(&sp, accent_rgb, sdf_clamp01((aa - d_fl) / (2.0f * aa)));
                        }
                    } else if (style == STYLE_PERCENT) {
                        shade_detailed_device_sdf(nx * 1.05f, ny * 1.05f, dev_id, inv_d * 1.05f, icon_rgb, accent_rgb, &sp);
                    } else {
                        float d_ring = sdf_abs(sdf_circle(nx, ny, R)) - rw;
                        float a_tr = sdf_clamp01((aa - d_ring) / (2.0f * aa));
                        blend_premul(&sp, track_rgb, a_tr);

                        if (pct > 0) {
                            float a_arc = 0.0f;
                            if (pct >= 100) {
                                a_arc = a_tr;
                            } else {
                                float ang = __builtin_atan2f(nx, -ny);
                                if (ang < 0.0f) ang += 2.0f * PI;
                                if (ang <= sweep) {
                                    a_arc = a_tr;
                                } else {
                                    float d_cap = sdf_min(sdf_circle(nx, ny + R, rw), sdf_circle(nx - cap_sx, ny - cap_cy, rw));
                                    a_arc = sdf_clamp01((aa - d_cap) / (2.0f * aa));
                                }
                            }
                            blend_premul(&sp, accent_rgb, a_arc);
                        }

                        shade_detailed_device_sdf(nx, ny, dev_id, inv_d, icon_rgb, accent_rgb, &sp);
                    }

                    sum_a += (sp >> 24) & 0xFFu;
                    sum_r += (sp >> 16) & 0xFFu;
                    sum_g += (sp >> 8)  & 0xFFu;
                    sum_b += sp & 0xFFu;
                }
            }
            if (sum_a > 0) {
                uint32_t out_a = sum_a >> 2;
                uint32_t out_r = sum_r >> 2;
                uint32_t out_g = sum_g >> 2;
                uint32_t out_b = sum_b >> 2;
                float sa = (float)out_a / 255.0f;
                uint32_t d = *px;
                float da = (float)((d >> 24) & 0xFFu) / 255.0f;
                float oa = sa + da * (1.0f - sa);
                float or_ = (float)out_r + (float)((d >> 16) & 0xFFu) * (1.0f - sa);
                float og_ = (float)out_g + (float)((d >> 8)  & 0xFFu) * (1.0f - sa);
                float ob_ = (float)out_b + (float)(d & 0xFFu) * (1.0f - sa);
                uint32_t A = (uint32_t)(oa * 255.0f + 0.5f); if (A > 255) A = 255;
                uint32_t R_ = (uint32_t)(or_ + 0.5f); if (R_ > 255) R_ = 255;
                uint32_t G_ = (uint32_t)(og_ + 0.5f); if (G_ > 255) G_ = 255;
                uint32_t B_ = (uint32_t)(ob_ + 0.5f); if (B_ > 255) B_ = 255;
                *px = (A << 24) | (R_ << 16) | (G_ << 8) | B_;
            }
        }
    }

    // Crisp charging bolt (sky blue) or full checkmark (emerald) badge overlay!
    draw_status_badge_sdf(bits, buf_w, buf_h, cx, cy, diam, chg, pct);
}

static void render_taskbar_strip(void) {
    if (!g_strip_hwnd) return;

    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    HWND notify = tb ? FindWindowExW(tb, NULL, L"TrayNotifyWnd", NULL) : NULL;
    if (!tb || !notify) {
        ShowWindow(g_strip_hwnd, SW_HIDE);
        g_strip_active = 0;
        sync_tray_fallback_mode();
        return;
    }

    RECT r_tb, r_nt;
    if (!GetWindowRect(tb, &r_tb) || !GetWindowRect(notify, &r_nt)) {
        ShowWindow(g_strip_hwnd, SW_HIDE);
        return;
    }

    int tb_w = r_tb.right - r_tb.left;
    int tb_h = r_tb.bottom - r_tb.top;
    if (tb_h <= 0 || tb_w < tb_h * 2) {
        ShowWindow(g_strip_hwnd, SW_HIDE);
        g_strip_active = 0;
        sync_tray_fallback_mode();
        return;
    }

    int32_t order[DEV_COUNT];
    int32_t pct[DEV_COUNT], chg[DEV_COUNT], style[DEV_COUNT], vis[DEV_COUNT], glow[DEV_COUNT];
    uint32_t acc[DEV_COUNT], fg[DEV_COUNT];
    int32_t pos_code, offset_px, offset_y, gap_px, icon_size, icon_style, corner_rad, sflags;
    uint32_t bg_u, hv_u, bd_u, sh_u, tx_u, tr_u;
    EnterCriticalSection(&g_lock);
    memcpy(order, g_tray_order, sizeof(order));
    pos_code   = g_strip_pos_code;
    offset_px  = g_strip_offset_px;
    offset_y   = g_strip_offset_y;
    gap_px     = g_strip_gap_px;
    icon_size  = g_strip_icon_size;
    icon_style = g_strip_icon_style;
    corner_rad = g_strip_corner_radius;
    sflags     = g_strip_flags;
    bg_u = g_strip_bg_rgb; hv_u = g_strip_hover_rgb; bd_u = g_strip_border_rgb;
    sh_u = g_strip_shadow_rgb; tx_u = g_strip_text_rgb; tr_u = g_strip_track_rgb;
    for (int i = 0; i < DEV_COUNT; i++) {
        vis[i]   = g_slots[i].visible;
        pct[i]   = g_slots[i].last_pct;
        chg[i]   = g_slots[i].last_chg;
        style[i] = g_slots[i].last_style < 0 ? STYLE_RING : g_slots[i].last_style;
        glow[i]  = ((sflags & 4) != 0) || ((g_slots[i].last_state & 0x10) != 0);
        acc[i]   = g_slots[i].last_accent ? g_slots[i].last_accent : 0x35D88B;
        fg[i]    = g_slots[i].last_icon_rgb ? g_slots[i].last_icon_rgb : 0xF2F4F8;
    }
    LeaveCriticalSection(&g_lock);

    int32_t show_list[DEV_COUNT];
    int count = 0;
    int any_glow = 0;
    for (int i = 0; i < DEV_COUNT; i++) {
        int id = order[i];
        if (id >= 0 && id < DEV_COUNT && vis[id]) {
            show_list[count++] = id;
            if (glow[id]) any_glow = 1;
        }
    }
    if (count == 0) {
        ShowWindow(g_strip_hwnd, SW_HIDE);
        g_strip_item_count = 0;
        g_strip_active = 0;
        g_last_tb_rect = r_tb;
        g_last_nt_rect = r_nt;
        g_strip_dirty = 0;
        sync_tray_fallback_mode();
        return;
    }

    if (icon_size < 22) icon_size = 22;
    if (icon_size > 60) icon_size = 60;
    if (gap_px < 0) gap_px = 0;
    if (gap_px > 24) gap_px = 24;
    if (offset_y < -24) offset_y = -24;
    if (offset_y > 24) offset_y = 24;

    int halo = any_glow ? 5 : 0;
    int tile_h = icon_size;
    int h = tile_h + halo * 2 + 4;
    int pad_outer = 4 + halo;
    int gap = gap_px;
    int active_style = style[show_list[0]];
    int pill_w = (active_style == STYLE_RING) ? (tile_h + 2) :
                 (active_style == STYLE_BAR)  ? (tile_h + 10) :
                                                (tile_h + (tile_h >= 40 ? 48 : 42));
    int total_w = pad_outer * 2 + count * pill_w + (count - 1) * gap;

    int x = r_nt.left - total_w - 8 - offset_px;
    if (pos_code == 1) x = r_tb.left + (tb_w - total_w) / 2 + offset_px;
    else if (pos_code == 2) x = r_tb.left + 12 + offset_px;
    int y = r_tb.top + (tb_h - h) / 2 + offset_y;
    if (x < r_tb.left + 4) x = r_tb.left + 4;
    if (x + total_w > r_nt.left - 4 && pos_code == 0) x = r_nt.left - total_w - 4;
    if (x + total_w > r_tb.right - 4) x = r_tb.right - total_w - 4;

    HDC screen = GetDC(NULL);
    HDC mem = CreateCompatibleDC(screen);

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = total_w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    uint32_t *bits = NULL;
    HBITMAP bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    HBITMAP old_bmp = (HBITMAP)SelectObject(mem, bmp);
    memset(bits, 0, (size_t)(total_w * h * 4));

    g_strip_item_count = count;
    int cur_x = pad_outer;

    // Neutral taskbar ring track (NO theme tint on floating logos!)
    uint32_t modern_track = 0x45474Fu;

    // Optional subtle backing capsule behind the whole strip (for bright wallpapers!)
    if ((sflags & 1) != 0 && icon_style != 2) {
        float cw = (float)total_w * 0.5f, ch = (float)h * 0.5f;
        float cr = (float)(corner_rad < 2 ? 2 : (corner_rad > 16 ? 16 : corner_rad));
        for (int py = 0; py < h; py++) {
            for (int px = 0; px < total_w; px++) {
                float d = sdf_round_box((float)px - cw, (float)py - ch, cw - 1.0f, ch - 1.0f, cr);
                blend_premul(&bits[py * total_w + px], bg_u, sdf_clamp01(0.5f - d) * 0.72f);
            }
        }
    }

    int tile_cy = h / 2;
    int y0 = tile_cy - tile_h / 2;
    int y1 = y0 + tile_h;

    for (int idx = 0; idx < count; idx++) {
        int id = show_list[idx];
        int x0 = cur_x;
        int x1 = cur_x + pill_w;

        g_strip_item_dev[idx] = id;
        g_strip_item_left[idx] = x0;
        g_strip_item_right[idx] = x1;

        uint32_t track_u = (icon_style == 2) ? tr_u : modern_track;

        // Only OLD style draws a framed card box with editable corner radius
        if (icon_style == 2) {
            int r = corner_rad < 2 ? 2 : (corner_rad > 16 ? 16 : corner_rad);
            uint32_t card_u = (g_strip_hover_dev == id) ? hv_u : bg_u;
            uint32_t bd_u_c = (pct[id] >= 0 && pct[id] < 20 && !chg[id]) ? acc[id] : bd_u;
            float rx0 = (float)x0, ry0 = (float)y0, rx1 = (float)x1, ry1 = (float)y1;
            float cx_b = (rx0 + rx1) * 0.5f, cy_b = (ry0 + ry1) * 0.5f;
            float hw = (rx1 - rx0) * 0.5f, hh = (ry1 - ry0) * 0.5f;
            int by0 = y0 > 0 ? y0 : 0;
            int by1 = (y1 + 2 < h) ? (y1 + 2) : (h - 1);
            int bx0 = x0 > 0 ? x0 : 0;
            int bx1 = (x1 + 2 < total_w) ? (x1 + 2) : (total_w - 1);
            for (int py = by0; py <= by1; py++) {
                for (int px = bx0; px <= bx1; px++) {
                    float ds = sdf_round_box((float)px - cx_b - 2.0f, (float)py - cy_b - 2.0f, hw, hh, (float)r);
                    blend_premul(&bits[py * total_w + px], sh_u, sdf_clamp01(0.5f - ds));
                    float db = sdf_round_box((float)px - cx_b, (float)py - cy_b, hw, hh, (float)r);
                    blend_premul(&bits[py * total_w + px], bd_u_c, sdf_clamp01(0.5f - db));
                    float di = db + 2.0f;
                    blend_premul(&bits[py * total_w + px], card_u, sdf_clamp01(0.5f - di));
                }
            }
        }

        if (active_style == STYLE_PERCENT) {
            // Crisp SDF detailed hardware logo + 2x supersampled percentage numeral
            int ico_cx = x0 + tile_h / 2 + 1;
            draw_smooth_tile_sdf(
                bits, total_w, h,
                ico_cx, tile_cy, tile_h - 1,
                id, pct[id], chg[id], STYLE_PERCENT, icon_style,
                acc[id], fg[id], track_u, g_strip_hover_dev == id, glow[id]
            );

            wchar_t txt[10];
            if (pct[id] < 0)       wcscpy_s(txt, 10, L"--");
            else if (pct[id] >= 100) wcscpy_s(txt, 10, L"100%");
            else                   swprintf_s(txt, 10, L"%d%%", pct[id]);

            int tx0 = x0 + tile_h;
            int tw = x1 - tx0 - 2;
            int show_bar = (sflags & 2) != 0;
            if (tw > 8) {
                // 2x supersampled text rendering eliminates blurry numerals on transparent strips
                int tw2 = tw * 2, h2 = h * 2;
                HDC tdc = CreateCompatibleDC(screen);
                BITMAPINFO tbmi;
                memset(&tbmi, 0, sizeof(tbmi));
                tbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                tbmi.bmiHeader.biWidth = tw2;
                tbmi.bmiHeader.biHeight = -h2;
                tbmi.bmiHeader.biPlanes = 1;
                tbmi.bmiHeader.biBitCount = 32;
                tbmi.bmiHeader.biCompression = BI_RGB;
                uint32_t *tbits = NULL;
                HBITMAP tbmp = CreateDIBSection(tdc, &tbmi, DIB_RGB_COLORS, (void **)&tbits, NULL, 0);
                HBITMAP told = (HBITMAP)SelectObject(tdc, tbmp);
                memset(tbits, 0, (size_t)(tw2 * h2 * 4));

                int fh = (tile_h >= 46) ? 17 : (tile_h >= 34 ? 14 : 12);
                HFONT font = CreateFontW(
                    -(fh * 2), 0, 0, 0, FW_EXTRABOLD, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                    ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI"
                );
                HGDIOBJ of = SelectObject(tdc, font);
                SetBkMode(tdc, TRANSPARENT);
                SetTextColor(tdc, RGB(255, 255, 255));
                RECT tr = { 0, (show_bar ? (y0 - 2) : y0) * 2, tw2, (show_bar ? (y1 - 6) : y1) * 2 };
                DrawTextW(tdc, txt, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(tdc, of);
                DeleteObject(font);

                uint32_t txt_u = (icon_style == 2) ? tx_u : fg[id];
                if (chg[id] && pct[id] < 100) txt_u = 0x38BDF8u;
                else if (pct[id] >= 0 && pct[id] < 20 && !chg[id]) txt_u = acc[id];
                for (int ty = 0; ty < h; ty++) {
                    const uint32_t *r0 = &tbits[(ty * 2) * tw2];
                    const uint32_t *r1 = &tbits[(ty * 2 + 1) * tw2];
                    for (int tx = 0; tx < tw; tx++) {
                        uint32_t lum = ((r0[tx * 2] & 0xFFu) + (r0[tx * 2 + 1] & 0xFFu) +
                                        (r1[tx * 2] & 0xFFu) + (r1[tx * 2 + 1] & 0xFFu)) >> 2;
                        if (lum > 6) {
                            blend_premul(&bits[ty * total_w + (tx0 + tx)], txt_u, (float)lum / 255.0f);
                        }
                    }
                }
                SelectObject(tdc, told);
                DeleteObject(tbmp);
                DeleteDC(tdc);

                // Optional crisp thin battery level bar under percentage (sflags bit 1)
                if (show_bar) {
                    float bar_hw = (float)(tw - 6) * 0.5f;
                    float bar_cx = (float)tx0 + (float)tw * 0.5f;
                    float bar_cy = (float)y1 - 7.0f;
                    int by_s = (int)(bar_cy - 4.0f); if (by_s < 0) by_s = 0;
                    int by_e = (int)(bar_cy + 4.0f); if (by_e >= h) by_e = h - 1;
                    int bx_s = (int)(bar_cx - bar_hw - 2.0f); if (bx_s < 0) bx_s = 0;
                    int bx_e = (int)(bar_cx + bar_hw + 2.0f); if (bx_e >= total_w) bx_e = total_w - 1;
                    float fill_f = (pct[id] > 0) ? ((pct[id] > 100 ? 100.0f : (float)pct[id]) / 100.0f) : 0.0f;
                    for (int py = by_s; py <= by_e; py++) {
                        for (int px = bx_s; px <= bx_e; px++) {
                            float dt = sdf_round_box((float)px - bar_cx, (float)py - bar_cy, bar_hw, 2.0f, 1.8f);
                            blend_premul(&bits[py * total_w + px], track_u, sdf_clamp01(0.6f - dt));
                            if (fill_f > 0.0f) {
                                float fhw = bar_hw * fill_f;
                                float fcx = (bar_cx - bar_hw) + fhw;
                                float df = sdf_round_box((float)px - fcx, (float)py - bar_cy, fhw, 2.0f, 1.8f);
                                blend_premul(&bits[py * total_w + px], acc[id], sdf_clamp01(0.6f - df));
                            }
                        }
                    }
                }
            }
        } else {
            // Razor-sharp pure SDF Ring or Bar + our detailed hardware logo!
            draw_smooth_tile_sdf(
                bits, total_w, h,
                (x0 + x1) / 2, tile_cy, tile_h,
                id, pct[id], chg[id], active_style, icon_style,
                acc[id], fg[id], track_u, g_strip_hover_dev == id, glow[id]
            );
        }

        cur_x += pill_w + gap;
    }

    POINT pt_src = { 0, 0 };
    POINT pt_dst = { x, y };
    SIZE sz = { total_w, h };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(g_strip_hwnd, screen, &pt_dst, &sz, mem, &pt_src, 0, &bf, ULW_ALPHA);
    // Keep position/size owned by UpdateLayeredWindow (SWP_NOMOVE|SWP_NOSIZE avoids DWM scale flicker/blur)
    SetWindowPos(g_strip_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);

    g_last_strip_rect.left = x; g_last_strip_rect.top = y;
    g_last_strip_rect.right = x + total_w; g_last_strip_rect.bottom = y + h;
    g_last_tb_rect = r_tb;
    g_last_nt_rect = r_nt;
    g_last_strip_dpi = get_hwnd_dpi_safe(tb);
    g_strip_dirty = 0;
    g_strip_active = 1;
    sync_tray_fallback_mode();

    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
}

// Walks Z-order above our strip in ~1us; returns 1 if Shell_TrayWnd rose above us.
static int is_taskbar_above_strip(HWND tb) {
    HWND w = GetWindow(g_strip_hwnd, GW_HWNDPREV);
    int steps = 0;
    while (w && steps < 64) {
        if (w == tb) return 1;
        w = GetWindow(w, GW_HWNDPREV);
        steps++;
    }
    return 0;
}

static void update_strip_placement(void) {
    if (!g_strip_hwnd) return;
    HWND tb = FindWindowW(L"Shell_TrayWnd", NULL);
    HWND notify = tb ? FindWindowExW(tb, NULL, L"TrayNotifyWnd", NULL) : NULL;
    if (!tb || !notify || !IsWindowVisible(tb)) {
        if (IsWindowVisible(g_strip_hwnd)) ShowWindow(g_strip_hwnd, SW_HIDE);
        return;
    }
    RECT r_tb, r_nt;
    if (GetWindowRect(tb, &r_tb) && GetWindowRect(notify, &r_nt)) {
        UINT cur_dpi = get_hwnd_dpi_safe(tb);
        int dpi_changed = (g_last_strip_dpi != 0 && cur_dpi != g_last_strip_dpi);
        int moved = !EqualRect(&r_tb, &g_last_tb_rect) || !EqualRect(&r_nt, &g_last_nt_rect);
        if (g_strip_dirty || moved || dpi_changed) {
            render_taskbar_strip();
            return;
        }
        // Lightweight Z-order self-heal (zero redraw!): keeps strip visible even after
        // clicking the taskbar, Start menu, or alt-tabbing out of fullscreen games!
        if (g_strip_active) {
            g_zorder_tick++;
            if (!IsWindowVisible(g_strip_hwnd) || (g_zorder_tick % 4 == 0 && is_taskbar_above_strip(tb))) {
                SetWindowPos(g_strip_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    }
}

static LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    // Explorer restart / display change / DPI change: re-render crisp & re-dock!
    if (g_msg_taskbar_created != 0 && msg == g_msg_taskbar_created) {
        g_strip_dirty = 1;
        g_anchor_added = 0;
        g_last_fallback_mode = -1;
        memset(&g_last_tb_rect, 0, sizeof(g_last_tb_rect));
        render_taskbar_strip();
        return 0;
    }
    if (msg == WM_DISPLAYCHANGE || msg == WM_SETTINGCHANGE || msg == WM_DPICHANGED) {
        g_strip_dirty = 1;
        g_last_strip_dpi = 0;
        render_taskbar_strip();
        return 0;
    }

    // Reorder icons & strip cleanly when requested
    if (msg == WM_APP + 299) {
        int32_t order[DEV_COUNT];
        EnterCriticalSection(&g_lock);
        memcpy(order, g_tray_order, sizeof(order));
        LeaveCriticalSection(&g_lock);
        for (int i = 0; i < DEV_COUNT; i++) remove_tray_icon(i);
        for (int i = 0; i < DEV_COUNT; i++) push_tray_icon(order[i]);
        g_strip_dirty = 1;
        render_taskbar_strip();
        return 0;
    }
    if (msg == WM_APP + 300) {
        g_strip_dirty = 1;
        render_taskbar_strip();
        return 0;
    }

    // Global Hotkeys (Ctrl+Alt+B / R / G / M)
    if (msg == WM_HOTKEY) {
        if (wp == HK_ID_DASH) InterlockedExchange(&g_pending_action, ACTION_HK_DASH);
        else if (wp == HK_ID_REFRESH) {
            InterlockedExchange(&g_force_mask, 7);
            if (g_hid_wake_ev) SetEvent(g_hid_wake_ev);
            InterlockedExchange(&g_pending_action, ACTION_HK_REFRESH);
        }
        else if (wp == HK_ID_OVERLAY) InterlockedExchange(&g_pending_action, ACTION_HK_OVERLAY);
        else if (wp == HK_ID_MIC) InterlockedExchange(&g_pending_action, ACTION_HK_MIC);
        return 0;
    }

    // Power wake refresh (like BatteryHub: refresh right away when PC wakes!)
    if (msg == WM_POWERBROADCAST) {
        if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) {
            g_g305_feat_idx = 0;
            InterlockedExchange(&g_force_mask, 7);
            if (g_hid_wake_ev) SetEvent(g_hid_wake_ev);
        }
        return TRUE;
    }

    // Event-driven USB/HID hotplug detection!
    if (msg == WM_DEVICECHANGE) {
        if (wp == DBT_DEVICEARRIVAL || wp == DBT_DEVICEREMOVECOMPLETE) {
            g_g305_feat_idx = 0;
            InterlockedExchange(&g_force_mask, 7);
            if (g_hid_wake_ev) SetEvent(g_hid_wake_ev);
        }
        return TRUE;
    }

    // Hover dwell monitor timer (tracks both classic tray icons AND the big taskbar strip!)
    if (msg == WM_TIMER && wp == TIMER_HOVER_ID) {
        update_strip_placement();

        POINT pt;
        GetCursorPos(&pt);

        int32_t cur_dev = (int32_t)InterlockedCompareExchange(&g_hover_dev, 0, 0);
        if (cur_dev >= 0) {
            int over_icon = 0;
            RECT rc;
            if (get_icon_rect(cur_dev, &rc)) {
                InflateRect(&rc, 4, 4);
                over_icon = PtInRect(&rc, pt);
            }
            int over_strip = 0;
            if (g_strip_hwnd && IsWindowVisible(g_strip_hwnd)) {
                RECT src;
                if (GetWindowRect(g_strip_hwnd, &src)) {
                    InflateRect(&src, 4, 4);
                    over_strip = PtInRect(&src, pt);
                }
            }
            int over_ov = 0;
            if (g_overlay_hwnd && IsWindowVisible(g_overlay_hwnd)) {
                RECT orc;
                if (GetWindowRect(g_overlay_hwnd, &orc)) {
                    InflateRect(&orc, 6, 6);
                    over_ov = PtInRect(&orc, pt);
                }
            }
            if (!over_icon && !over_strip && !over_ov) {
                InterlockedExchange(&g_hover_dev, -1);
                g_hover_candidate = -1;
                g_strip_hover_cand = -1;
                if (g_strip_hover_dev != -1) {
                    g_strip_hover_dev = -1;
                    g_strip_dirty = 1;
                    render_taskbar_strip();
                }
            }
        } else if (g_strip_hover_cand >= 0 && g_strip_hwnd && IsWindowVisible(g_strip_hwnd)) {
            RECT src;
            if (GetWindowRect(g_strip_hwnd, &src) && PtInRect(&src, pt)) {
                if (GetTickCount64() - g_strip_hover_ms >= 180) {
                    InterlockedExchange(&g_hover_dev, g_strip_hover_cand);
                }
            } else {
                g_strip_hover_cand = -1;
            }
        } else if (g_hover_candidate >= 0) {
            RECT rc;
            if (get_icon_rect(g_hover_candidate, &rc)) {
                InflateRect(&rc, 4, 4);
                if (PtInRect(&rc, pt)) {
                    if (GetTickCount64() - g_last_hover_move_ms >= 180) {
                        InterlockedExchange(&g_hover_x, (LONG)((rc.left + rc.right) / 2));
                        InterlockedExchange(&g_hover_y, (LONG)rc.top);
                        InterlockedExchange(&g_hover_dev, g_hover_candidate);
                    }
                } else {
                    g_hover_candidate = -1;
                }
            }
        }
        return 0;
    }

    // Handle anchor tray icon click/menu (shown only when strip is hidden/vertical)
    if (msg == TRAY_ANCHOR_MSG) {
        if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
            InterlockedExchange(&g_pending_action, ACTION_SHOW_DASH);
            if (g_main_hwnd) bm_window_show((uint64_t)(uintptr_t)g_main_hwnd);
            return 0;
        }
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            POINT pt; GetCursorPos(&pt);
            open_context_menu_at(hwnd, pt);
            return 0;
        }
        return 0;
    }

    if (msg >= TRAY_MSG_BASE && msg < TRAY_MSG_BASE + DEV_COUNT) {
        int32_t dev_id = (int32_t)(msg - TRAY_MSG_BASE);
        if (lp == WM_MOUSEMOVE) {
            RECT rc;
            if (get_icon_rect(dev_id, &rc)) {
                g_last_hover_rect = rc;
                g_last_hover_rect_valid = 1;
                InterlockedExchange(&g_hover_x, (LONG)((rc.left + rc.right) / 2));
                InterlockedExchange(&g_hover_y, (LONG)rc.top);
            } else {
                POINT pt;
                GetCursorPos(&pt);
                InterlockedExchange(&g_hover_x, pt.x);
                InterlockedExchange(&g_hover_y, pt.y);
            }
            if (g_hover_candidate != dev_id) {
                g_hover_candidate = dev_id;
                g_last_hover_move_ms = GetTickCount64();
            }
            // If overlay already visible for another device, switch immediately
            int32_t cur_dev = (int32_t)InterlockedCompareExchange(&g_hover_dev, 0, 0);
            if (cur_dev >= 0 && cur_dev != dev_id) {
                InterlockedExchange(&g_hover_dev, dev_id);
            }
            return 0;
        }
        if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
            InterlockedExchange(&g_hover_dev, -1);
            InterlockedExchange(&g_pending_action, ACTION_SHOW_DASH);
            if (g_main_hwnd && IsWindow(g_main_hwnd)) {
                ShowWindow(g_main_hwnd, SW_SHOW);
                if (IsIconic(g_main_hwnd)) ShowWindow(g_main_hwnd, SW_RESTORE);
                SetForegroundWindow(g_main_hwnd);
            }
            return 0;
        }
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            InterlockedExchange(&g_hover_dev, -1);
            POINT pt;
            GetCursorPos(&pt);
            open_context_menu_at(hwnd, pt);
            return 0;
        }
        return 0;
    }

    if (msg == WM_DESTROY) {
        KillTimer(hwnd, TIMER_HOVER_ID);
        if (g_hotkeys_registered) {
            UnregisterHotKey(hwnd, HK_ID_DASH);
            UnregisterHotKey(hwnd, HK_ID_REFRESH);
            UnregisterHotKey(hwnd, HK_ID_OVERLAY);
            UnregisterHotKey(hwnd, HK_ID_MIC);
            g_hotkeys_registered = 0;
        }
        if (g_game_hwnd) { DestroyWindow(g_game_hwnd); g_game_hwnd = NULL; }
        if (g_dev_notify) {
            UnregisterDeviceNotification(g_dev_notify);
            g_dev_notify = NULL;
        }
        if (g_anchor_added) {
            NOTIFYICONDATAW nid;
            memset(&nid, 0, sizeof(nid));
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd;
            nid.uID = TRAY_ANCHOR_ID;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            g_anchor_added = 0;
        }
        for (int i = 0; i < DEV_COUNT; i++) {
            remove_tray_icon(i);
            if (g_slots[i].hicon) {
                DestroyIcon(g_slots[i].hicon);
                g_slots[i].hicon = NULL;
            }
        }
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI tray_thread_proc(LPVOID param) {
    (void)param;
    enable_dpi_aware_thread();
    g_msg_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    HINSTANCE hinst = GetModuleHandleW(NULL);

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = tray_wnd_proc;
    wc.hInstance = hinst;
    wc.lpszClassName = L"BloodyBatteryTrayV2";
    RegisterClassExW(&wc);

    g_tray_hwnd = CreateWindowExW(
        0, L"BloodyBatteryTrayV2", L"BloodyBatteryTray",
        WS_OVERLAPPED, 0, 0, 0, 0,
        NULL, NULL, hinst, NULL
    );

    WNDCLASSEXW swc;
    memset(&swc, 0, sizeof(swc));
    swc.cbSize = sizeof(swc);
    swc.lpfnWndProc = strip_wnd_proc;
    swc.hInstance = hinst;
    swc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    swc.lpszClassName = L"BloodyBatteryStripV1";
    RegisterClassExW(&swc);

    g_strip_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"BloodyBatteryStripV1", L"BloodyBatteryStrip",
        WS_POPUP, 0, 0, 100, 40,
        NULL, NULL, hinst, NULL
    );
    render_taskbar_strip();

    DEV_BROADCAST_DEVICEINTERFACE_W dbi;
    memset(&dbi, 0, sizeof(dbi));
    dbi.dbcc_size = sizeof(dbi);
    dbi.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    dbi.dbcc_classguid = GUID_DEVINTF_HID;
    g_dev_notify = RegisterDeviceNotificationW(g_tray_hwnd, &dbi, DEVICE_NOTIFY_WINDOW_HANDLE);

    SetTimer(g_tray_hwnd, TIMER_HOVER_ID, 100, NULL);

    // Register global hotkeys if enabled
    if (g_hotkeys_enabled) {
        RegisterHotKey(g_tray_hwnd, HK_ID_DASH,    MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'B');
        RegisterHotKey(g_tray_hwnd, HK_ID_REFRESH, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'R');
        RegisterHotKey(g_tray_hwnd, HK_ID_OVERLAY, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'G');
        RegisterHotKey(g_tray_hwnd, HK_ID_MIC,     MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'M');
        g_hotkeys_registered = 1;
    }

    // Create click-through floating Game Overlay HUD window
    WNDCLASSEXW gwc;
    memset(&gwc, 0, sizeof(gwc));
    gwc.cbSize = sizeof(gwc);
    gwc.lpfnWndProc = DefWindowProcW;
    gwc.hInstance = hinst;
    gwc.lpszClassName = L"BloodyGameOverlayV1";
    RegisterClassExW(&gwc);

    g_game_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        L"BloodyGameOverlayV1", L"BloodyGameOverlay",
        WS_POPUP, 0, 0, 220, 46,
        NULL, NULL, hinst, NULL
    );

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Exported FFI API for BloodLang
// ---------------------------------------------------------------------------

int32_t bm_init(void) {
    if (InterlockedCompareExchange(&g_initialized, 1, 0) != 0) return 1;
    enable_dpi_aware_process();
    InitializeCriticalSection(&g_lock);
    for (int i = 0; i < DEV_COUNT; i++) {
        memset(&g_slots[i], 0, sizeof(DevSlot));
        g_slots[i].rx_len = -5;
        g_slots[i].bt_percent = -1;
        g_slots[i].visible = 1;
        g_slots[i].last_pct = -999;
        g_slots[i].last_style = -1;
        g_slots[i].last_state = -1;
    }
    InterlockedExchange(&g_running, 1);
    g_hid_wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_tray_thread = CreateThread(NULL, 0, tray_thread_proc, NULL, 0, NULL);
    g_hid_thread  = CreateThread(NULL, 0, hid_worker_proc, NULL, 0, NULL);
    return (g_tray_thread && g_hid_thread) ? 1 : 0;
}

void bm_shutdown(void) {
    if (!g_initialized) return;
    InterlockedExchange(&g_running, 0);
    if (g_hid_wake_ev) SetEvent(g_hid_wake_ev);
    if (g_tray_hwnd) PostMessageW(g_tray_hwnd, WM_CLOSE, 0, 0);
    if (g_hid_thread) { WaitForSingleObject(g_hid_thread, 2500); CloseHandle(g_hid_thread); g_hid_thread = NULL; }
    if (g_tray_thread) { WaitForSingleObject(g_tray_thread, 2000); CloseHandle(g_tray_thread); g_tray_thread = NULL; }
    if (g_hid_wake_ev) { CloseHandle(g_hid_wake_ev); g_hid_wake_ev = NULL; }
}

void bm_set_main_hwnd(uint64_t hwnd_val) { g_main_hwnd = (HWND)(uintptr_t)hwnd_val; }
void bm_set_overlay_hwnd(uint64_t hwnd_val) { g_overlay_hwnd = (HWND)(uintptr_t)hwnd_val; }

void bm_worker_set_config(int32_t interval_ms, int32_t en_h, int32_t en_m, int32_t en_k) {
    if (interval_ms < 10000) interval_ms = 10000;
    InterlockedExchange(&g_poll_interval_ms, interval_ms);
    InterlockedExchange(&g_dev_enabled[DEV_HEADSET],  en_h ? 1 : 0);
    InterlockedExchange(&g_dev_enabled[DEV_MOUSE],    en_m ? 1 : 0);
    InterlockedExchange(&g_dev_enabled[DEV_KEYBOARD], en_k ? 1 : 0);
}

void bm_request_refresh(int32_t dev_mask) {
    InterlockedOr(&g_force_mask, dev_mask);
    if (g_hid_wake_ev) SetEvent(g_hid_wake_ev);
}

int32_t bm_get_snapshot_gen(void) {
    return (int32_t)InterlockedCompareExchange(&g_snapshot_gen, 0, 0);
}

int32_t bm_get_raw_frame(int32_t dev_id, uint8_t *out_ptr, size_t out_len) {
    if (dev_id < 0 || dev_id >= DEV_COUNT) return -3;
    EnterCriticalSection(&g_lock);
    int32_t status = g_slots[dev_id].rx_len;
    if (out_ptr && out_len > 0 && status > 0) {
        size_t n = out_len < FRAME_LEN ? out_len : FRAME_LEN;
        memcpy(out_ptr, g_slots[dev_id].rx, n);
    }
    LeaveCriticalSection(&g_lock);
    return status;
}

int64_t bm_get_raw_timestamp(int32_t dev_id) {
    if (dev_id < 0 || dev_id >= DEV_COUNT) return 0;
    EnterCriticalSection(&g_lock);
    int64_t ts = g_slots[dev_id].timestamp_s;
    LeaveCriticalSection(&g_lock);
    return ts;
}

int32_t bm_get_raw_bt_percent(int32_t dev_id) {
    if (dev_id < 0 || dev_id >= DEV_COUNT) return -1;
    EnterCriticalSection(&g_lock);
    int32_t p = g_slots[dev_id].bt_percent;
    LeaveCriticalSection(&g_lock);
    return p;
}

int32_t bm_get_last_error(int32_t dev_id, uint8_t *out_ptr, size_t out_len) {
    if (dev_id < 0 || dev_id >= DEV_COUNT || !out_ptr || out_len == 0) return 0;
    EnterCriticalSection(&g_lock);
    int n = WideCharToMultiByte(
        CP_UTF8, 0, g_slots[dev_id].last_err, -1,
        (char *)out_ptr, (int)out_len, NULL, NULL
    );
    LeaveCriticalSection(&g_lock);
    return n > 1 ? (n - 1) : 0;
}

void bm_tray_update(
    int32_t dev_id, int32_t visible, int32_t style,
    int32_t pct, int32_t chg, int32_t state_code,
    uint32_t accent_rgb, uint32_t icon_rgb, int32_t dark_bg,
    const uint8_t *tip_ptr, size_t tip_len
) {
    if (dev_id < 0 || dev_id >= DEV_COUNT) return;

    EnterCriticalSection(&g_lock);
    int vis_changed = (g_slots[dev_id].visible != (visible ? 1 : 0));
    g_slots[dev_id].visible = visible ? 1 : 0;
    utf8_to_wide(tip_ptr, tip_len, g_slots[dev_id].tooltip, 128);

    int need_render =
        g_slots[dev_id].hicon == NULL ||
        g_slots[dev_id].last_style != style ||
        g_slots[dev_id].last_pct != pct ||
        g_slots[dev_id].last_chg != chg ||
        g_slots[dev_id].last_state != state_code ||
        g_slots[dev_id].last_accent != accent_rgb ||
        g_slots[dev_id].last_icon_rgb != icon_rgb ||
        g_slots[dev_id].last_dark != dark_bg;

    HICON old_icon = NULL;
    if (need_render) {
        old_icon = g_slots[dev_id].hicon;
        g_slots[dev_id].hicon = render_tray_icon_ssaa(
            dev_id, style, pct, chg, accent_rgb, icon_rgb, dark_bg
        );
        g_slots[dev_id].last_style = style;
        g_slots[dev_id].last_pct = pct;
        g_slots[dev_id].last_chg = chg;
        g_slots[dev_id].last_state = state_code;
        g_slots[dev_id].last_accent = accent_rgb;
        g_slots[dev_id].last_icon_rgb = icon_rgb;
        g_slots[dev_id].last_dark = dark_bg;
    }
    LeaveCriticalSection(&g_lock);

    if ((need_render || vis_changed) && g_tray_hwnd) {
        PostMessageW(g_tray_hwnd, WM_APP + 300, 0, 0);
    }
    if (old_icon) DestroyIcon(old_icon);
}

void bm_set_strip_appearance(
    int32_t pos_code, int32_t offset_px, int32_t offset_y,
    int32_t gap_px, int32_t icon_size,
    int32_t icon_style, int32_t corner_radius, int32_t strip_flags,
    uint32_t bg_rgb, uint32_t hover_rgb, uint32_t border_rgb,
    uint32_t shadow_rgb, uint32_t text_rgb, uint32_t track_rgb
) {
    if (icon_size < 22) icon_size = 22;
    if (icon_size > 60) icon_size = 60;
    if (gap_px < 0) gap_px = 0;
    if (gap_px > 24) gap_px = 24;
    if (offset_y < -24) offset_y = -24;
    if (offset_y > 24) offset_y = 24;

    EnterCriticalSection(&g_lock);
    int changed =
        g_strip_pos_code      != pos_code ||
        g_strip_offset_px     != offset_px ||
        g_strip_offset_y      != offset_y ||
        g_strip_gap_px        != gap_px ||
        g_strip_icon_size     != icon_size ||
        g_strip_icon_style    != icon_style ||
        g_strip_corner_radius != corner_radius ||
        g_strip_flags         != strip_flags ||
        g_strip_bg_rgb        != bg_rgb ||
        g_strip_hover_rgb     != hover_rgb ||
        g_strip_border_rgb    != border_rgb ||
        g_strip_shadow_rgb    != shadow_rgb ||
        g_strip_text_rgb      != text_rgb ||
        g_strip_track_rgb     != track_rgb;
    g_strip_pos_code      = pos_code;
    g_strip_offset_px     = offset_px;
    g_strip_offset_y      = offset_y;
    g_strip_gap_px        = gap_px;
    g_strip_icon_size     = icon_size;
    g_strip_icon_style    = icon_style;
    g_strip_corner_radius = corner_radius;
    g_strip_flags         = strip_flags;
    g_strip_bg_rgb        = bg_rgb;
    g_strip_hover_rgb     = hover_rgb;
    g_strip_border_rgb    = border_rgb;
    g_strip_shadow_rgb    = shadow_rgb;
    g_strip_text_rgb      = text_rgb;
    g_strip_track_rgb     = track_rgb;
    LeaveCriticalSection(&g_lock);
    if (changed && g_tray_hwnd) PostMessageW(g_tray_hwnd, WM_APP + 300, 0, 0);
}

int32_t bm_get_strip_offset_px(void) {
    EnterCriticalSection(&g_lock);
    int32_t v = g_strip_offset_px;
    LeaveCriticalSection(&g_lock);
    return v;
}

void bm_set_hotkeys_enabled(int32_t enabled) {
    g_hotkeys_enabled = enabled ? 1 : 0;
    if (!g_tray_hwnd) return;
    if (g_hotkeys_enabled && !g_hotkeys_registered) {
        RegisterHotKey(g_tray_hwnd, HK_ID_DASH,    MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'B');
        RegisterHotKey(g_tray_hwnd, HK_ID_REFRESH, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'R');
        RegisterHotKey(g_tray_hwnd, HK_ID_OVERLAY, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'G');
        RegisterHotKey(g_tray_hwnd, HK_ID_MIC,     MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'M');
        g_hotkeys_registered = 1;
    } else if (!g_hotkeys_enabled && g_hotkeys_registered) {
        UnregisterHotKey(g_tray_hwnd, HK_ID_DASH);
        UnregisterHotKey(g_tray_hwnd, HK_ID_REFRESH);
        UnregisterHotKey(g_tray_hwnd, HK_ID_OVERLAY);
        UnregisterHotKey(g_tray_hwnd, HK_ID_MIC);
        g_hotkeys_registered = 0;
    }
}

void bm_play_alert_sound(void) {
    MessageBeep(MB_ICONWARNING);
}

void bm_open_folder(const uint8_t *path_ptr, size_t path_len) {
    wchar_t wide[512];
    utf8_to_wide(path_ptr, path_len, wide, 512);
    if (wide[0] != L'\0') {
        ShellExecuteW(NULL, L"open", wide, NULL, NULL, SW_SHOWNORMAL);
    }
}

// ---------------------------------------------------------------------------
// CoreAudio Default Capture Device Microphone Mute Control
// ---------------------------------------------------------------------------

static int32_t coreaudio_mic_op(int do_toggle) {
    HRESULT hr_init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    int did_init = SUCCEEDED(hr_init);

    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioEndpointVolume *vol = NULL;
    int32_t result = -1;

    HRESULT hr = CoCreateInstance(
        &BM_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
        &BM_IID_IMMDeviceEnumerator, (void **)&en
    );
    if (SUCCEEDED(hr) && en) {
        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eCapture, eConsole, &dev);
        if (SUCCEEDED(hr) && dev) {
            hr = IMMDevice_Activate(
                dev, &BM_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void **)&vol
            );
            if (SUCCEEDED(hr) && vol) {
                BOOL muted = FALSE;
                if (SUCCEEDED(IAudioEndpointVolume_GetMute(vol, &muted))) {
                    if (do_toggle) {
                        BOOL next = !muted;
                        if (SUCCEEDED(IAudioEndpointVolume_SetMute(vol, next, NULL))) {
                            result = next ? 1 : 0;
                        }
                    } else {
                        result = muted ? 1 : 0;
                    }
                }
                IAudioEndpointVolume_Release(vol);
            }
            IMMDevice_Release(dev);
        }
        IMMDeviceEnumerator_Release(en);
    }

    if (did_init) CoUninitialize();
    return result;
}

int32_t bm_get_mic_muted(void) {
    return coreaudio_mic_op(0);
}

int32_t bm_toggle_mic_mute(void) {
    return coreaudio_mic_op(1);
}

void bm_update_game_overlay(
    int32_t enabled, int32_t corner, int32_t opacity_pct, int32_t low_only,
    int32_t p0, int32_t c0, uint32_t a0,
    int32_t p1, int32_t c1, uint32_t a1,
    int32_t p2, int32_t c2, uint32_t a2,
    uint32_t bg_rgb, uint32_t border_rgb, uint32_t text_rgb
) {
    if (!g_game_hwnd) return;
    if (!enabled) {
        g_game_last_sig = 0;
        ShowWindow(g_game_hwnd, SW_HIDE);
        return;
    }

    int pcts[3] = { p0, p1, p2 };
    int chgs[3] = { c0, c1, c2 };
    uint32_t accs[3] = { a0, a1, a2 };
    int show_ids[3];
    int count = 0;
    for (int i = 0; i < 3; i++) {
        if (pcts[i] < 0) continue;
        if (low_only && (pcts[i] >= 20 || chgs[i])) continue;
        show_ids[count++] = i;
    }
    if (count == 0) {
        g_game_last_sig = 0;
        ShowWindow(g_game_hwnd, SW_HIDE);
        return;
    }

    // Fast signature check avoids redundant Game Overlay layered window redraws
    uint64_t sig = 1469598103934665603ULL;
    #define HMIX(v) do { sig ^= (uint64_t)(uint32_t)(v); sig *= 1099511628211ULL; } while (0)
    HMIX(corner); HMIX(opacity_pct); HMIX(low_only); HMIX(count);
    HMIX(bg_rgb); HMIX(border_rgb); HMIX(text_rgb);
    for (int i = 0; i < count; i++) { int id = show_ids[i]; HMIX(id); HMIX(pcts[id]); HMIX(chgs[id]); HMIX(accs[id]); }
    #undef HMIX
    if (sig == g_game_last_sig && IsWindowVisible(g_game_hwnd)) return;
    g_game_last_sig = sig;

    const int W = 12 + count * 76;
    const int H = 40;
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int x = (corner == 0 || corner == 2) ? (wa.left + 16) : (wa.right - W - 16);
    int y = (corner == 0 || corner == 1) ? (wa.top + 16)  : (wa.bottom - H - 16);

    HDC screen = GetDC(NULL);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = W;
    bmi.bmiHeader.biHeight = -H;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    uint32_t *bits = NULL;
    HBITMAP bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    HBITMAP old_bmp = (HBITMAP)SelectObject(mem, bmp);
    memset(bits, 0, (size_t)(W * H * 4));

    // Clean SDF rounded capsule backdrop
    float cx_b = W * 0.5f, cy_b = H * 0.5f;
    for (int py = 0; py < H; py++) {
        for (int px = 0; px < W; px++) {
            float d = sdf_round_box((float)px - cx_b, (float)py - cy_b, cx_b - 1.0f, cy_b - 1.0f, 9.0f);
            blend_premul(&bits[py * W + px], border_rgb, sdf_clamp01(0.5f - d) * 0.90f);
            blend_premul(&bits[py * W + px], bg_rgb, sdf_clamp01(-0.8f - d) * 0.92f);
        }
    }

    for (int i = 0; i < count; i++) {
        int id = show_ids[i];
        int ix = 10 + i * 76;
        draw_smooth_tile_sdf(bits, W, H, ix + 15, H / 2, 26, id, pcts[id], chgs[id], STYLE_RING, 0, accs[id], accs[id], 0x45474Fu, 0, 0);

        wchar_t txt[10];
        swprintf_s(txt, 10, L"%d%%", pcts[id]);
        HDC tdc = CreateCompatibleDC(screen);
        BITMAPINFO tbmi = bmi;
        tbmi.bmiHeader.biWidth = 42;
        uint32_t *tbits = NULL;
        HBITMAP tbmp = CreateDIBSection(tdc, &tbmi, DIB_RGB_COLORS, (void **)&tbits, NULL, 0);
        HBITMAP told = (HBITMAP)SelectObject(tdc, tbmp);
        memset(tbits, 0, (size_t)(42 * H * 4));
        HFONT font = CreateFontW(-14, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        HGDIOBJ of = SelectObject(tdc, font);
        SetBkMode(tdc, TRANSPARENT);
        SetTextColor(tdc, RGB(255, 255, 255));
        RECT tr = { 0, 0, 42, H };
        DrawTextW(tdc, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(tdc, of);
        DeleteObject(font);
        for (int ty = 0; ty < H; ty++) {
            for (int tx = 0; tx < 42; tx++) {
                uint32_t lum = tbits[ty * 42 + tx] & 0xFFu;
                if (lum > 10) blend_premul(&bits[ty * W + (ix + 31 + tx)], text_rgb, (float)lum / 255.0f);
            }
        }
        SelectObject(tdc, told);
        DeleteObject(tbmp);
        DeleteDC(tdc);
    }

    if (opacity_pct < 40) opacity_pct = 40;
    if (opacity_pct > 100) opacity_pct = 100;
    BYTE alpha = (BYTE)((opacity_pct * 255) / 100);
    POINT pt_src = { 0, 0 }, pt_dst = { x, y };
    SIZE sz = { W, H };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA };
    UpdateLayeredWindow(g_game_hwnd, screen, &pt_dst, &sz, mem, &pt_src, 0, &bf, ULW_ALPHA);
    SetWindowPos(g_game_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);

    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, screen);
}

void bm_tray_reorder(int32_t o0, int32_t o1, int32_t o2) {
    EnterCriticalSection(&g_lock);
    int changed = (g_tray_order[0] != o0 || g_tray_order[1] != o1 || g_tray_order[2] != o2);
    g_tray_order[0] = o0;
    g_tray_order[1] = o1;
    g_tray_order[2] = o2;
    LeaveCriticalSection(&g_lock);
    if (changed && g_tray_hwnd) {
        PostMessageW(g_tray_hwnd, WM_APP + 299, 0, 0);
    }
}

void bm_notify_low(
    int32_t dev_id,
    const uint8_t *title_ptr, size_t title_len,
    const uint8_t *body_ptr, size_t body_len
) {
    if (!g_tray_hwnd || dev_id < 0 || dev_id >= DEV_COUNT) return;
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_tray_hwnd;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_WARNING | NIIF_RESPECT_QUIET_TIME;
    utf8_to_wide(title_ptr, title_len, nid.szInfoTitle, 64);
    utf8_to_wide(body_ptr, body_len, nid.szInfo, 256);

    if (g_anchor_added) {
        nid.uID = TRAY_ANCHOR_ID;
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    } else if (g_slots[dev_id].added) {
        nid.uID = TRAY_ICON_BASE + (UINT)dev_id;
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    } else {
        // Temporarily register notification anchor for toast delivery, without keeping clutter
        HICON ico = render_tray_icon_ssaa(dev_id, STYLE_RING, -1, 0, 0xEA6962, 0xEBDBB2, 1);
        nid.uID = TRAY_ANCHOR_ID;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_INFO;
        nid.uCallbackMessage = TRAY_ANCHOR_MSG;
        nid.hIcon = ico;
        wcscpy_s(nid.szTip, 128, L"Battery Monitor");
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            g_anchor_added = 1;
        }
        if (ico) DestroyIcon(ico);
    }
}

int32_t bm_poll_action(void) {
    return (int32_t)InterlockedExchange(&g_pending_action, ACTION_NONE);
}

int32_t bm_get_hover_device(void) {
    return (int32_t)InterlockedCompareExchange(&g_hover_dev, 0, 0);
}

int64_t bm_get_hover_anchor(void) {
    uint64_t x = (uint64_t)(uint32_t)InterlockedCompareExchange(&g_hover_x, 0, 0);
    uint64_t y = (uint64_t)(uint32_t)InterlockedCompareExchange(&g_hover_y, 0, 0);
    return (int64_t)(x | (y << 32));
}

void bm_window_show(uint64_t hwnd_val) {
    HWND hw = (HWND)(uintptr_t)hwnd_val;
    if (!hw || !IsWindow(hw)) return;

    ShowWindow(hw, SW_SHOW);
    if (IsIconic(hw)) {
        ShowWindow(hw, SW_RESTORE);
    }
    SetWindowPos(hw, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);

    // Ensure foreground activation succeeds even when triggered from the tray thread
    HWND fg = GetForegroundWindow();
    DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, NULL) : 0;
    DWORD cur_tid = GetCurrentThreadId();
    BOOL attached = FALSE;
    if (fg_tid != 0 && fg_tid != cur_tid) {
        attached = AttachThreadInput(cur_tid, fg_tid, TRUE);
    }
    BringWindowToTop(hw);
    SetForegroundWindow(hw);
    SetActiveWindow(hw);
    if (attached) {
        AttachThreadInput(cur_tid, fg_tid, FALSE);
    }
}

void bm_window_hide(uint64_t hwnd_val) {
    HWND hw = (HWND)(uintptr_t)hwnd_val;
    if (!hw) return;
    ShowWindow(hw, SW_HIDE);
}

void bm_position_overlay(uint64_t hwnd_val, int32_t anchor_x, int32_t anchor_y, int32_t w, int32_t h, int32_t show) {
    HWND hw = (HWND)(uintptr_t)hwnd_val;
    if (!hw) return;
    if (!show) {
        ShowWindow(hw, SW_HIDE);
        return;
    }

    POINT pt = { anchor_x, anchor_y };
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    int x = anchor_x - w / 2;
    int y = anchor_y - h - 10;
    if (x + w > mi.rcWork.right - 8) x = mi.rcWork.right - w - 8;
    if (x < mi.rcWork.left + 8) x = mi.rcWork.left + 8;
    if (y < mi.rcWork.top + 8) y = anchor_y + 28;
    if (y + h > mi.rcWork.bottom - 8) y = mi.rcWork.bottom - h - 8;

    SetWindowPos(hw, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void bm_set_window_icon(uint64_t hwnd_val, int32_t style, int32_t pct, uint32_t accent_rgb, uint32_t icon_rgb, int32_t dark_bg) {
    HWND hw = (HWND)(uintptr_t)hwnd_val;
    if (!hw) return;
    HICON icon_sm = render_icon_ssaa_sized(DEV_HEADSET, style, pct, 0, accent_rgb, icon_rgb, dark_bg, get_tray_icon_px());
    HICON icon_lg = render_icon_ssaa_sized(DEV_HEADSET, style, pct, 0, accent_rgb, icon_rgb, dark_bg, get_window_icon_px());
    if (icon_lg) SendMessageW(hw, WM_SETICON, ICON_BIG, (LPARAM)icon_lg);
    if (icon_sm) SendMessageW(hw, WM_SETICON, ICON_SMALL, (LPARAM)icon_sm);
}

int32_t bm_get_windows_light_theme(void) {
    DWORD val = 0, sz = sizeof(val);
    LONG rc = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD, NULL, &val, &sz
    );
    return (rc == ERROR_SUCCESS && val == 1) ? 1 : 0;
}

int32_t bm_get_startup_enabled(void) {
    wchar_t buf[512];
    DWORD sz = sizeof(buf);
    LONG rc = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
        L"BloodyBatteryMonitor",
        RRF_RT_REG_SZ, NULL, buf, &sz
    );
    return (rc == ERROR_SUCCESS) ? 1 : 0;
}

int32_t bm_set_startup_enabled(int32_t enabled) {
    HKEY hkey = NULL;
    LONG rc = RegOpenKeyExW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
        0, KEY_SET_VALUE, &hkey
    );
    if (rc != ERROR_SUCCESS) return 0;

    if (enabled) {
        wchar_t exe[512];
        DWORD len = GetModuleFileNameW(NULL, exe, 512);
        if (len == 0 || len >= 512) { RegCloseKey(hkey); return 0; }
        wchar_t quoted[520];
        swprintf_s(quoted, 520, L"\"%s\"", exe);
        DWORD cb = (DWORD)((wcslen(quoted) + 1) * sizeof(wchar_t));
        rc = RegSetValueExW(hkey, L"BloodyBatteryMonitor", 0, REG_SZ, (const BYTE *)quoted, cb);
    } else {
        rc = RegDeleteValueW(hkey, L"BloodyBatteryMonitor");
        if (rc == ERROR_FILE_NOT_FOUND) rc = ERROR_SUCCESS;
    }

    RegCloseKey(hkey);
    return (rc == ERROR_SUCCESS) ? 1 : 0;
}

int64_t bm_get_unix_time(void) { return now_unix_s(); }
uint64_t bm_get_uptime_ms(void) { return (uint64_t)GetTickCount64(); }

int32_t bm_is_cursor_over_hwnd(uint64_t hwnd_val) {
    HWND hw = (HWND)(uintptr_t)hwnd_val;
    if (!hw || !IsWindowVisible(hw)) return 0;
    POINT pt; GetCursorPos(&pt);
    RECT rc; if (!GetWindowRect(hw, &rc)) return 0;
    return PtInRect(&rc, pt) ? 1 : 0;
}

void bm_get_work_area(int32_t *out_ptr, size_t out_len) {
    if (!out_ptr || out_len < 4) return;
    RECT rc;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &rc, 0);
    out_ptr[0] = rc.left;
    out_ptr[1] = rc.top;
    out_ptr[2] = rc.right;
    out_ptr[3] = rc.bottom;
}
