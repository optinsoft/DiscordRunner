// Localization implementation: two tables, switching a pointer to the active one.
#include "i18n.h"
#include <string.h>

static const wchar_t* EN[STR_COUNT] = {
    /* STR_TRAY_TIP */              L"DiscordRunner - SOCKS5 tunnel for Discord",
    /* STR_MENU_PROCESSES */        L"Processes",
    /* STR_MENU_NO_PROCESSES */     L"Discord is not running",
    /* STR_MENU_START */            L"Start Discord",
    /* STR_MENU_EXIT */             L"Exit",
    /* STR_MENU_ABOUT */            L"About...",

    /* STR_STATE_RUNNING */         L"Tunnel running",
    /* STR_STATE_NO_PROXY */        L"Tunnel: no proxy",
    /* STR_STATE_PROXY_NOT_FOUND */ L"Tunnel: proxy not found",
    /* STR_STATE_PORT_BUSY */       L"Tunnel: port busy",
    /* STR_STATE_NOT_RUNNING */     L"Tunnel not running",

    /* STR_BALLOON_DISCORD_CLOSED */L"Discord closed. The tunnel keeps running.\nExit: right-click the tray icon.",
    /* STR_BALLOON_NO_PROXY */      L"Tunnel not started: SOCKS5 proxy is not set.\nSet \"proxy\" in DiscordRunner.json and restart DiscordRunner.",

    /* STR_LOG_CHAIN_STARTED */     L"Discord chain is running - tunnel is active",
    /* STR_LOG_CHAIN_GONE */        L"Discord chain not seen - tunnel keeps running",
    /* STR_LOG_HEARTBEAT */         L"alive (heartbeat)",
    /* STR_LOG_AUTOLAUNCH_OFF */    L"Discord auto-start is disabled (launch=false) - start it from the tray menu",
    /* STR_LOG_LAUNCH_FAILED */     L"Failed to start %LOCALAPPDATA%\\Discord\\Update.exe",
    /* STR_LOG_SETTINGS_SAVED */    L"Settings saved: %ls",
    /* STR_LOG_CONFIG_WRITE_FAILED*/L"Failed to write DiscordRunner.json",
    /* STR_LOG_CONFIG_DIR */        L"Discord dir: %ls",
    /* STR_LOG_BAD_CONFIG_KEY */    L"Invalid \"proxy\" in DiscordRunner.json: %ls",
    /* STR_LOG_CONFIG_PARSE_FAILED*/L"Failed to parse DiscordRunner.json - using defaults",
    /* STR_LOG_NO_ADMIN */          L"WARNING: not running as administrator - the tunnel may fail to start",
    /* STR_LOG_TUNNEL_ACTIVE */     L"Tunnel is up: Discord -> socks5://%hs:%u%hs",
    /* STR_LOG_NO_UDP_SUFFIX */     L" (no UDP)",
    /* STR_LOG_RELAY_PORT */        L"Local relay port: %u",
    /* STR_LOG_NO_PROXY_SET */      L"Tunnel not started: SOCKS5 proxy is not set",
    /* STR_LOG_RESOLVE_FAILED */    L"Failed to resolve proxy address: %hs:%u",
    /* STR_LOG_PORT_BUSY */         L"Failed to open local port %u (busy?)",
    /* STR_LOG_TUNNEL_FAIL */       L"Tunnel start failed (%d): administrator rights, wintun.dll next to the exe and no other VPN adapter are required",
    /* STR_LOG_TARGET */            L"target pid=%u: %ls -> %ls",
    /* STR_LOG_STOPPING */          L"Stopping the tunnel...",
    /* STR_LOG_IFACE_OK */          L"Physical %hs interface: idx=%u alias=%ls",
    /* STR_LOG_IFACE_MISSING */     L"Physical %hs interface: not defined",

    /* STR_VIA_SOCKS5 */            L"socks5",
    /* STR_VIA_DIRECT */            L"direct",
    /* STR_UDP_ASSOC_LABEL */       L"socks5 (udp assoc)",

    /* STR_ERR_PREFIX */            L"Error: ",
    /* STR_ERR_NO_PROXY */          L"SOCKS5 proxy is not set (neither on the command line nor in DiscordRunner.json)",
    /* STR_ERR_UNKNOWN_FLAG */      L"Error: unknown flag %hs",
    /* STR_ERR_EXTRA_ARG */         L"Error: extra argument %hs",
    /* STR_ERR_LISTEN_NO_VALUE */   L"Error: --listen requires a value",
    /* STR_ERR_LISTEN_INVALID */    L"Error: invalid --listen value: %hs (expected port 1-65535)",
    /* STR_ERR_ONLY_SOCKS5 */       L"only socks5:// scheme is supported",
    /* STR_ERR_UNCLOSED_BRACKET */  L"unclosed ]",
    /* STR_ERR_EXPECTED_PORT */     L"expected :port after ]",
    /* STR_ERR_NO_HOST */           L"proxy host is not specified",
    /* STR_ERR_PORT_INVALID */      L"invalid port in proxy specification: %hs (expected 1-65535)",
    /* STR_ERR_LANG_NO_VALUE */     L"Error: --lang requires a value",
    /* STR_ERR_LANG_UNKNOWN */      L"Error: unknown language code: %hs (supported: en, ru)",
    /* STR_ERR_NO_DISCORD_DIR */    L"Discord install dir not found: %LOCALAPPDATA%\\Discord\\",
    /* STR_WSASTARTUP_FAILED */     L"WSAStartup failed",
    /* STR_ABOUT_TITLE */          L"About DiscordRunner",
    /* STR_ABOUT_BODY */           L"Discord Runner v%s\n\nLaunch desktop Discord client and route all of its traffic through a SOCKS5 proxy.\n\nAuthor: Vitaly Yakovlev, optinsoft\n<A HREF=\"%s\">%s</A>",

    /* STR_TASK_NEED_ADMIN */       L"Administrator rights are required to manage the scheduled task",
    /* STR_TASK_INSTALLED_LOGON */  L"Scheduled task \"DiscordRunner\" created: auto-start at logon, runs elevated (no UAC).\n"
                                    L"Remove: DiscordRunner.exe --remove-task",
    /* STR_TASK_INSTALLED_MANUAL */ L"Scheduled task \"DiscordRunner\" created: manual start only, runs elevated (no UAC).\n"
                                    L"Run:   schtasks /run /tn DiscordRunner\n"
                                    L"Remove: DiscordRunner.exe --remove-task",
    /* STR_TASK_INSTALL_FAILED */   L"Failed to create the scheduled task",
    /* STR_TASK_REMOVED */          L"Scheduled task \"DiscordRunner\" removed",
    /* STR_TASK_REMOVE_FAILED */    L"Failed to remove the scheduled task",

    /* STR_USAGE */                 L"DiscordRunner - launch Discord through a SOCKS5 proxy\n\n"
                                    L"Usage: DiscordRunner.exe [socks5-proxy] [--no-udp] [--listen N] [--save] [--no-notify]\n"
                                    L"                 [--no-launch] [--verbose] [--console] [--lang en|ru] [--help]\n"
                                    L"                 [--install-task] [--remove-task]\n"
                                    L"                 [--no-notify] [--no-launch] [--verbose] [--console] [--lang en|ru]\n\n"
                                    L"  [socks5-proxy]  socks5://[user:pass@]host[:port] or host:port;\n"
                                    L"                  can be omitted if set in DiscordRunner.json\n"
                                    L"  --no-udp        do not tunnel UDP (voice calls require UDP ASSOCIATE\n"
                                    L"                  support on the SOCKS5 server)\n"
                                    L"  --listen N      local relay port (default 7800)\n"
                                    L"  --no-notify     disable the \"Discord closed\" tray notification\n"
                                    L"  --no-launch     do not start Discord automatically (start it from\n"
                                    L"                  the tray menu)\n"
                                    L"  --save          save the current effective settings to DiscordRunner.json\n"
                                    L"  --verbose       log direct (non-target) traffic as well\n"
                                    L"  --console       keep the console visible (log to console instead of\n"
                                    L"                  DiscordRunner.log)\n"
                                    L"  --lang en|ru    UI language (default: en)\n"
                                    L"  --install-task  register a scheduled task (auto-start at logon, no UAC)\n"
                                    L"  --task-manual   with --install-task: demand-start only (no logon trigger)\n"
                                    L"  --remove-task   remove the scheduled task\n"
                                    L"  --help, -h      show this help\n\n"
                                    L"Settings are stored in %LOCALAPPDATA%\\DiscordRunner\\DiscordRunner.json\n"
                                    L"and created automatically on first run; the command line takes priority\n"
                                    L"over the config.\n",
    /* STR_PAUSE */ L"\nPress Enter to exit...",
    /* STR_MENU_EDIT_CONFIG */      L"Edit Configuration",
    /* STR_LOG_MENU_EDIT */         L"Menu: opening DiscordRunner.json in Notepad",
    /* STR_ELEVATING */             L"Relaunching with administrator rights...",
    /* STR_ELEVATION_DECLINED */    L"Elevation declined - the tunnel will not start",
    /* STR_ALREADY_RUNNING */       L"DiscordRunner is already running",
    /* STR_BALLOON_ALREADY_RUNNING */L"DiscordRunner is already running.",
};

static const wchar_t* RU[STR_COUNT] = {
    /* STR_TRAY_TIP */              L"DiscordRunner - SOCKS5-туннель для Discord",
    /* STR_MENU_PROCESSES */        L"Процессы",
    /* STR_MENU_NO_PROCESSES */     L"Discord не запущен",
    /* STR_MENU_START */            L"Запустить Discord",
    /* STR_MENU_EXIT */             L"Выход",
    /* STR_MENU_ABOUT */            L"О программе...",

    /* STR_STATE_RUNNING */         L"Туннель работает",
    /* STR_STATE_NO_PROXY */        L"Туннель: нет прокси",
    /* STR_STATE_PROXY_NOT_FOUND */ L"Туннель: прокси не найден",
    /* STR_STATE_PORT_BUSY */       L"Туннель: порт занят",
    /* STR_STATE_NOT_RUNNING */     L"Туннель не запущен",

    /* STR_BALLOON_DISCORD_CLOSED */L"Discord закрыт. Туннель продолжает работать.\nВыход: правый клик по иконке в трее.",
    /* STR_BALLOON_NO_PROXY */      L"Туннель не запущен: SOCKS5-прокси не задан.\nУкажите \"proxy\" в DiscordRunner.json и перезапустите DiscordRunner.",

    /* STR_LOG_CHAIN_STARTED */     L"Цепочка Discord запущена - туннель активен",
    /* STR_LOG_CHAIN_GONE */        L"Цепочка Discord не видна - туннель продолжает работать",
    /* STR_LOG_HEARTBEAT */         L"работаю (heartbeat)",
    /* STR_LOG_AUTOLAUNCH_OFF */    L"Автозапуск Discord отключен (launch=false) - запустите через меню в трее",
    /* STR_LOG_LAUNCH_FAILED */     L"Не удалось запустить %LOCALAPPDATA%\\Discord\\Update.exe",
    /* STR_LOG_SETTINGS_SAVED */    L"Настройки сохранены: %ls",
    /* STR_LOG_CONFIG_WRITE_FAILED*/L"Не удалось записать конфиг DiscordRunner.json",
    /* STR_LOG_CONFIG_DIR */        L"Каталог Discord: %ls",
    /* STR_LOG_BAD_CONFIG_KEY */    L"Некорректный \"proxy\" в DiscordRunner.json: %ls",
    /* STR_LOG_CONFIG_PARSE_FAILED*/L"Не удалось разобрать DiscordRunner.json - использую значения по умолчанию",
    /* STR_LOG_NO_ADMIN */          L"ВНИМАНИЕ: запущено без прав администратора - туннель может не подняться",
    /* STR_LOG_TUNNEL_ACTIVE */     L"Туннель активен: Discord -> socks5://%hs:%u%hs",
    /* STR_LOG_NO_UDP_SUFFIX */     L" (без UDP)",
    /* STR_LOG_RELAY_PORT */        L"Локальный релей: порт %u",
    /* STR_LOG_NO_PROXY_SET */      L"Туннель не запущен: SOCKS5-прокси не задан",
    /* STR_LOG_RESOLVE_FAILED */    L"Не удалось разрешить адрес прокси: %hs:%u",
    /* STR_LOG_PORT_BUSY */         L"Не удалось открыть локальный порт %u (занят?)",
    /* STR_LOG_TUNNEL_FAIL */       L"Ошибка запуска туннеля (%d): нужны права администратора, wintun.dll рядом с exe и отсутствие другого VPN-адаптера",
    /* STR_LOG_TARGET */            L"target pid=%u: %ls -> %ls",
    /* STR_LOG_STOPPING */          L"Останавливаю туннель...",
    /* STR_LOG_IFACE_OK */          L"Физический %hs-интерфейс: idx=%u alias=%ls",
    /* STR_LOG_IFACE_MISSING */     L"Физический %hs-интерфейс: не определён",

    /* STR_VIA_SOCKS5 */            L"socks5",
    /* STR_VIA_DIRECT */            L"напрямую",
    /* STR_UDP_ASSOC_LABEL */       L"socks5 (udp assoc)",

    /* STR_ERR_PREFIX */            L"Ошибка: ",
    /* STR_ERR_NO_PROXY */          L"SOCKS5-прокси не указан (ни в командной строке, ни в DiscordRunner.json)",
    /* STR_ERR_UNKNOWN_FLAG */      L"Ошибка: неизвестный флаг %hs",
    /* STR_ERR_EXTRA_ARG */         L"Ошибка: лишний аргумент %hs",
    /* STR_ERR_LISTEN_NO_VALUE */   L"Ошибка: у флага --listen не указано значение",
    /* STR_ERR_LISTEN_INVALID */    L"Ошибка: неверное значение --listen: %hs (ожидается порт 1-65535)",
    /* STR_ERR_ONLY_SOCKS5 */       L"поддерживается только схема socks5://",
    /* STR_ERR_UNCLOSED_BRACKET */  L"не закрыта ]",
    /* STR_ERR_EXPECTED_PORT */     L"ожидается :порт после ]",
    /* STR_ERR_NO_HOST */           L"не указан хост прокси",
    /* STR_ERR_PORT_INVALID */      L"неверный порт в спецификации прокси: %hs (ожидается 1-65535)",
    /* STR_ERR_LANG_NO_VALUE */     L"Ошибка: у флага --lang не указано значение",
    /* STR_ERR_LANG_UNKNOWN */      L"Ошибка: неизвестный код языка: %hs (поддерживаются en, ru)",
    /* STR_ERR_NO_DISCORD_DIR */    L"Не найден каталог установки Discord: %LOCALAPPDATA%\\Discord\\",
    /* STR_WSASTARTUP_FAILED */     L"Ошибка WSAStartup",
    /* STR_ABOUT_TITLE */          L"О программе DiscordRunner",
    /* STR_ABOUT_BODY */           L"DiscordRunner v%s\n\nЗапуск десктопного Discord и перенаправление его трафика через SOCKS5-прокси.\n\nАвтор: Vitaly Yakovlev, optinsoft\n<A HREF=\"%s\">%s</A>",

    /* STR_TASK_NEED_ADMIN */       L"Для управления назначенным заданием нужны права администратора",
    /* STR_TASK_INSTALLED_LOGON */  L"Назначенное задание \"DiscordRunner\" создано: автостарт при входе в систему, запуск без UAC.\n"
                                    L"Удалить: DiscordRunner.exe --remove-task",
    /* STR_TASK_INSTALLED_MANUAL */ L"Назначенное задание \"DiscordRunner\" создано: только ручной запуск, с полными правами (без UAC).\n"
                                    L"Запуск: schtasks /run /tn DiscordRunner\n"
                                    L"Удалить: DiscordRunner.exe --remove-task",
    /* STR_TASK_INSTALL_FAILED */   L"Не удалось создать назначенное задание",
    /* STR_TASK_REMOVED */          L"Назначенное задание \"DiscordRunner\" удалено",
    /* STR_TASK_REMOVE_FAILED */    L"Не удалось удалить назначенное задание",

    /* STR_USAGE */                 L"DiscordRunner - запуск Discord через SOCKS5-прокси\n\n"
                                    L"Использование: DiscordRunner.exe [socks5-прокси] [--no-udp] [--listen N] [--save] [--no-notify]\n"
                                    L"                 [--no-launch] [--verbose] [--console] [--lang en|ru] [--help]\n"
                                    L"                 [--install-task] [--remove-task]\n"
                                    L"                 [--no-notify] [--no-launch] [--verbose] [--console] [--lang en|ru]\n\n"
                                    L"  [socks5-прокси]  socks5://[user:pass@]host[:port] или host:port;\n"
                                    L"                   можно не указывать, если задан в DiscordRunner.json\n"
                                    L"  --no-udp         не перенаправлять UDP (без него голосовые звонки требуют\n"
                                    L"                   поддержки UDP ASSOCIATE у SOCKS5-сервера)\n"
                                    L"  --listen N       локальный порт релея (по умолчанию 7800)\n"
                                    L"  --no-notify      отключить уведомление «Discord закрыт» в трее\n"
                                    L"  --no-launch      не запускать Discord автоматически (запуск через меню в трее)\n"
                                    L"  --save           сохранить текущие настройки в DiscordRunner.json\n"
                                    L"  --verbose        логировать и прямой (нецелевой) трафик, не только SOCKS5\n"
                                    L"  --console        не скрывать консоль (лог в консоль, а не в DiscordRunner.log)\n"
                                    L"  --lang en|ru     язык интерфейса (по умолчанию: en)\n"
                                    L"  --install-task  создать назначенное задание (автостарт при входе, без UAC)\n"
                                    L"  --task-manual   с --install-task: только ручной запуск (без триггера логона)\n"
                                    L"  --remove-task   удалить назначенное задание\n"
                                    L"  --help, -h       показать эту справку\n\n"
                                    L"Настройки хранятся в %LOCALAPPDATA%\\DiscordRunner\\DiscordRunner.json\n"
                                    L"и создаются автоматически при первом запуске; командная строка имеет\n"
                                    L"приоритет над конфигом.\n",
    /* STR_PAUSE */ L"\nНажмите Enter для выхода...",
    /* STR_MENU_EDIT_CONFIG */      L"Редактировать конфиг",
    /* STR_LOG_MENU_EDIT */         L"Меню: открытие DiscordRunner.json в Блокноте",
    /* STR_ELEVATING */             L"Перезапуск с правами администратора...",
    /* STR_ELEVATION_DECLINED */    L"Повышение прав отклонено - туннель не будет запущен",
    /* STR_ALREADY_RUNNING */       L"DiscordRunner уже запущен",
    /* STR_BALLOON_ALREADY_RUNNING */L"DiscordRunner уже запущен.",
};

static const wchar_t** cur = EN;   /* English is the default locale */

void lang_set(const char* lang) {
    if (lang && _stricmp(lang, "ru") == 0) cur = RU;
    else cur = EN;
}

const char* lang_get() {
    return cur == RU ? "ru" : "en";
}

const wchar_t* S(int id) {
    if (id < 0 || id >= STR_COUNT) return L"";
    return cur[id];
}
