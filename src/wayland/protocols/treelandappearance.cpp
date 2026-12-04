// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "treelandappearance.h"

TreelandAppearance::TreelandAppearance()
    : QWaylandClientExtensionTemplate<TreelandAppearance>(InterfaceVersion)
    , QtWayland::treeland_appearance_v1()
{
    connect(this, &TreelandAppearance::activeChanged, this, [this] {
        // Retire the old proxy before Qt binds a replacement global.
        if (!isActive() && isInitialized())
            destroy();
    });
    initialize();
}

TreelandAppearance::~TreelandAppearance()
{
    if (isInitialized())
        destroy();
}

void TreelandAppearance::treeland_appearance_v1_color_scheme(uint32_t scheme)
{
    Q_EMIT colorSchemeChanged(scheme);
}

void TreelandAppearance::treeland_appearance_v1_accent_color(uint32_t r, uint32_t g, uint32_t b)
{
    if (r > 255 || g > 255 || b > 255)
        return;
    Q_EMIT accentColorChanged(QColor(int(r), int(g), int(b)));
}
