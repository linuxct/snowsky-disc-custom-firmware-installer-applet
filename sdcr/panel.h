#ifndef INSTALLER_PANEL_H
#define INSTALLER_PANEL_H

#include "menu.h"

int panel_open(int preview);
int panel_preview(const struct page *page);
void panel_close(void);
int select_page(const struct page *page, int focus);
const char *busy(const char *title, const char *text, const char *(*action)(void *), void *data);

#endif
