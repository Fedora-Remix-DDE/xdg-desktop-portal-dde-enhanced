// SPDX-FileCopyrightText: 2025 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "toplevelmodel.h"

#include <QString>

#include <functional>

class QObject;

namespace AMHelpers
{
QString getLocaleOrDefaultValue(const QStringMap &value, const QString &targetKey, const QString &fallbackKey);
void nameFromAMAsync(const QString &appID,
                     QObject *context,
                     std::function<void(QString)> callback);
void infoFromAMAsync(const QString &appID,
                     QObject *context,
                     std::function<void(QString name, QString icon)> callback);
}
