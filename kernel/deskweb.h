/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef MERGEDOS_DESKWEB_H
#define MERGEDOS_DESKWEB_H
/*
 * The browser window's kernel side (browser/ is portable): its memory, files,
 * network and keys. Everything but deskweb_key() runs on the desktop thread.
 */
#include "browser/browser.h"
#include "desktop/desktop.h"

bool deskweb_start(int scale);          /* allocate if needed; false: no memory */
void deskweb_attach(int win, struct desk_rect content, const char *address);
void deskweb_close(void);               /* give everything back */
bool deskweb_owns(struct desktop *d, int win);
const char *deskweb_title(void);
void deskweb_paint(struct desk_rect content);
bool deskweb_click(int x, int y);       /* true: repaint */
bool deskweb_key(int c);                /* any thread: queued */
bool deskweb_service(void);             /* true: repaint */

#endif
