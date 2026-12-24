// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>
#include <QString>
#include "common/settings_common.h"

class QAbstractButton;
class QDialog;

namespace ConfigurationShared {
class Builder;
}

/// Settings share codes: one page's (or every shareable page's) settings as a short line of text
/// that can be pasted into the global configuration or a game's properties.
///
/// Format: `LX<version>[z].<section>.<payload>`. A code stands for every setting of the section;
/// to stay short, the payload lists only values that differ from the defaults, as `key=value`
/// pairs joined by `;` (values percent-encoded, using each setting's ToString/LoadString), and
/// pasting puts every unlisted setting back to its default. With `z`, the payload is the
/// base64url (no padding) of the qCompress'd pair list, used when that is shorter.
namespace SettingsShare {

constexpr int FormatVersion = 1;

struct Entry {
    std::string key;
    std::string value;
};

struct Decoded {
    QString section;
    std::vector<Entry> entries;
};

QString Encode(const QString& section, const std::vector<Entry>& entries);
std::optional<Decoded> Decode(const QString& code, QString& error);

struct DialogHooks {
    /// Section id of the open page, or empty when it holds no shareable settings.
    std::function<QString()> current_section;
    /// Creates the fields of pages not opened yet, so a code can fill them. May be empty.
    std::function<void()> build_fields;
    /// The dialog's widget builder: codes are read from and pasted into its fields.
    const ConfigurationShared::Builder* builder = nullptr;
};

/// The code of a section as its fields show it; empty for an unknown section.
QString CodeFor(const QString& section, const ConfigurationShared::Builder& builder);

/// Sets a section's fields to match a code, without asking.
/// @returns How many fields changed, or nothing when the code cannot be used (see `error`).
std::optional<int> FillFields(const QString& code, const ConfigurationShared::Builder& builder,
                              QString& error);

/// Shows the button and gives it the menu: copy this page, copy all, paste a code.
/// Pasting previews the change, then sets the fields; the dialog saves them as any other edit.
void AddShareButton(QDialog* dialog, QAbstractButton* button, DialogHooks hooks);

} // namespace SettingsShare
