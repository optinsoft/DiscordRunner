#pragma once
// DiscordRunner localization: English (default) and Russian.
// In-code string tables: for two locales this is simpler and more reliable
// than STRINGTABLE/resource DLLs (FindResourceEx by LANGID).
//
// Usage:
//   lang_set("ru");                 // before the first S() call
//   proxy_logw(S(STR_STATE_RUNNING));
//
// Protocol/crash diagnostic strings are deliberately not localized (English).

enum StrId {
    // --- GUI (tray/menu) ---
    STR_TRAY_TIP,
    STR_MENU_PROCESSES,
    STR_MENU_NO_PROCESSES,
    STR_MENU_START,
    STR_MENU_EXIT,
    STR_MENU_ABOUT,
    // --- tunnel status indicator ---
    STR_STATE_RUNNING,
    STR_STATE_NO_PROXY,
    STR_STATE_PROXY_NOT_FOUND,
    STR_STATE_PORT_BUSY,
    STR_STATE_NOT_RUNNING,

    // --- notifications ---
    STR_BALLOON_DISCORD_CLOSED,
    STR_BALLOON_NO_PROXY,

    // --- log/state ---
    STR_LOG_CHAIN_STARTED,
    STR_LOG_CHAIN_GONE,
    STR_LOG_HEARTBEAT,
    STR_LOG_AUTOLAUNCH_OFF,
    STR_LOG_LAUNCH_FAILED,
    STR_LOG_SETTINGS_SAVED,
    STR_LOG_CONFIG_WRITE_FAILED,
    STR_LOG_CONFIG_DIR,
    STR_LOG_BAD_CONFIG_KEY,
    STR_LOG_CONFIG_PARSE_FAILED,
    STR_LOG_NO_ADMIN,
    STR_LOG_TUNNEL_ACTIVE,
    STR_LOG_NO_UDP_SUFFIX,
    STR_LOG_RELAY_PORT,
    STR_LOG_NO_PROXY_SET,
    STR_LOG_RESOLVE_FAILED,
    STR_LOG_PORT_BUSY,
    STR_LOG_TUNNEL_FAIL,
    STR_LOG_TARGET,
    STR_LOG_STOPPING,
    STR_LOG_IFACE_OK,
    STR_LOG_IFACE_MISSING,

    // --- actions/routes ---
    STR_VIA_SOCKS5,
    STR_VIA_DIRECT,
    STR_UDP_ASSOC_LABEL,

    // --- argument/config errors ---
    STR_ERR_PREFIX,
    STR_ERR_NO_PROXY,
    STR_ERR_UNKNOWN_FLAG,
    STR_ERR_EXTRA_ARG,
    STR_ERR_LISTEN_NO_VALUE,
    STR_ERR_LISTEN_INVALID,
    STR_ERR_ONLY_SOCKS5,
    STR_ERR_UNCLOSED_BRACKET,
    STR_ERR_EXPECTED_PORT,
    STR_ERR_NO_HOST,
    STR_ERR_PORT_INVALID,
    STR_ERR_LANG_NO_VALUE,
    STR_ERR_LANG_UNKNOWN,
    STR_ERR_NO_DISCORD_DIR,
    STR_WSASTARTUP_FAILED,
    STR_ABOUT_TITLE,
    STR_ABOUT_BODY,
	
    // --- scheduled task (UAC-free launch) ---
    STR_TASK_NEED_ADMIN,
    STR_TASK_INSTALLED_LOGON,
    STR_TASK_INSTALLED_MANUAL,
    STR_TASK_INSTALL_FAILED,
    STR_TASK_REMOVED,
    STR_TASK_REMOVE_FAILED,

    // --- help (full text) ---
    STR_USAGE,
    STR_PAUSE,
    STR_MENU_EDIT_CONFIG,
    STR_LOG_MENU_EDIT,
    STR_ELEVATING,
    STR_ELEVATION_DECLINED,
    STR_ALREADY_RUNNING,
    STR_BALLOON_ALREADY_RUNNING,

    STR_COUNT
};

// Set the language: "en" (default) or "ru"; an unknown code falls back to en.
void lang_set(const char* lang);
// The current language ("en"/"ru").
const char* lang_get();
// The string of the current locale. Unknown id -> empty string.
const wchar_t* S(int id);
