#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later

class GS;

namespace gs_terminal_presentation
{
    // The game executor has joined. Publish its outstanding presentation, if
    // any, without taking another guest snapshot or queuing another Present.
    void retire(GS &gs);
}
