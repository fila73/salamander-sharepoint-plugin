// SPDX-FileCopyrightText: 2026 fila73
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Opens the plugin's own sharepoint.chm (see help.cpp for how the file is found).
// helpID == 0 shows the table of contents, otherwise the topic mapped to helpID.
// Main thread only. Shows a localized message box when the CHM cannot be found.
void OpenPluginHelp(HWND parent, UINT helpID = 0);
