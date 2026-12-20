/**
 * @file    app_cmd.c
 * @brief   All App-layer shell commands: reboot, page, info
 *
 * Previously split across dash_cmd.c / page_cmd.c / info_cmd.c.
 * Consolidated here. Build system picks up this file automatically
 * via the wildcard rule, no extra config needed.
 */
#include "shell.h"
#include "main.h"
#include "ui_manager.h"
#include "sysinfo.h"
#include <stdio.h>
#include <string.h>

/* ======================== reboot ======================== */

static int cmd_reboot(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    printf("system rebooting ...\r\n");
    HAL_Delay(20);
    NVIC_SystemReset();
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0)|SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN)|SHELL_CMD_DISABLE_RETURN,
                 reboot, cmd_reboot, restart the MCU);

/* ======================== page ======================== */

static const char *page_name(UI_Page_t p)
{
    switch (p)
    {
    case UI_PAGE_HEALTH:  return "dash (health dashboard)";
    case UI_PAGE_CLOCK:   return "clock (RTC)";
    case UI_PAGE_ESP:     return "esp (WiFi)";
    case UI_PAGE_SYSINFO: return "info (system)";
    default:              return "unknown";
    }
}

static int cmd_page(int argc, char *argv[])
{
    if (argc < 2)
    {
        printf("Current page: %s\r\n", page_name(UiMgr_GetPage()));
        printf("Usage: page <dash|clock|esp|info>\r\n");
        return 0;
    }

    UI_Page_t target;
    const char *name = argv[1];

    if      (strcmp(name, "dash")  == 0) target = UI_PAGE_HEALTH;
    else if (strcmp(name, "clock") == 0) target = UI_PAGE_CLOCK;
    else if (strcmp(name, "esp")   == 0) target = UI_PAGE_ESP;
    else if (strcmp(name, "info")  == 0) target = UI_PAGE_SYSINFO;
    else
    {
        printf("Unknown page '%s'. Valid: dash clock esp info\r\n", name);
        return -1;
    }

    UiMgr_SetPage(target);
    printf("Switched to page: %s\r\n", page_name(target));
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0)|SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN)|SHELL_CMD_DISABLE_RETURN,
                 page, cmd_page, Switch UI page);

/* ======================== info ======================== */

static int cmd_info(int argc, char *argv[])
{
    SysUI_PrintSerial();

    if (UiMgr_GetPage() != UI_PAGE_SYSINFO)
    {
        printf("\r\nAuto-switching LCD to SYSINFO page...\r\n");
        UiMgr_SetPage(UI_PAGE_SYSINFO);
    }
    return 0;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0)|SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN)|SHELL_CMD_DISABLE_RETURN,
                 info, cmd_info, Print system info and switch LCD page);