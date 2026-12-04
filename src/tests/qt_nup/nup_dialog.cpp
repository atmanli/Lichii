// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QFile>
#include <QApplication>
#include <QDoubleSpinBox>
#include <QImage>
#include <QLineEdit>
#include <QLocale>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSlider>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QtEndian>

#include <cmath>
#include <filesystem>
#include <vector>

#include "common/fs/path_util.h"
#include "common/settings.h"
#include "lichii/configuration/configure_post_processing.h"
#include "lichii/configuration/shared_widget.h"
#include "lichii/nup_dialogs.h"
#include "lichii/spotlight/settings_page.h"
#include "video_core/post_processing/fx_chain.h"
#include "video_core/post_processing/fx_effect.h"

namespace {

QByteArray ReadRecord(const QString& path, int package, quint16 type) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || !file.seek(0x80 + 0x30 + package * 0x40 + 0x20)) {
        return {};
    }
    const auto extent = file.read(12);
    if (extent.size() != 12 || !file.seek(qFromLittleEndian<quint64>(extent.constData()))) {
        return {};
    }
    const auto block = file.read(qFromLittleEndian<quint32>(extent.constData() + 8));
    for (qsizetype pos = 0; pos + 8 <= block.size();) {
        const auto* header = block.constData() + pos;
        const qsizetype size = qFromLittleEndian<quint32>(header + 4);
        if (size > block.size() - pos - 8) {
            return {};
        }
        if (qFromLittleEndian<quint16>(header) == type) {
            return block.mid(pos, 8 + size);
        }
        pos += 8 + size;
    }
    return {};
}

class NupDialogTest : public QObject {
    Q_OBJECT

private slots:
    void renamePreservesBuildIds();
    void publisherEdits_data();
    void publisherEdits();
    void cropZoomNumberStaysInSyncWithSlider();
    void sliderRestoreDoesNotTriggerOverride();
    void sliderBindingPreservesLoadedValue();
    void offStepValueSurvivesSliderBinding();
    void integerSpinProxyUsesNormalizedSource();
    void doubleSpinProxyUsesNormalizedSource();
    void postProcessingEditPersistsWhenSliderDoesNotMove();
};

void NupDialogTest::renamePreservesBuildIds() {
    const auto fixture = QFINDTESTDATA("shifted_base_update.nup");
    QVERIFY(!fixture.isEmpty());
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto path = temp.filePath(QStringLiteral("edited.nup"));
    QVERIFY(QFile::copy(fixture, path));
    const auto archive = std::filesystem::path(path.toStdU16String());
    const auto base_id = ReadRecord(fixture, 0, 0x0006);
    const auto update_id = ReadRecord(fixture, 1, 0x0006);
    QCOMPARE(base_id.size(), 40);
    QCOMPARE(update_id.size(), 40);
    QVERIFY(base_id != update_id);

    ArchiveEditDialog dialog(ArchiveEditDialog::Format::Nup, archive,
                             FileSys::Nup::ProbeNupMetadata(archive));
    auto* name = dialog.findChild<QLineEdit*>(QStringLiteral("nupEditName"));
    QVERIFY(name);
    QTest::keyClicks(name, QStringLiteral("Edited title"));
    const auto edit = dialog.Edit();
    QVERIFY(edit.title_name == std::string("Edited title"));
    std::string error;
    QVERIFY2(FileSys::Nup::EditNupMetadata(archive, edit, &error) ==
                 FileSys::Nup::EditResult::Success,
             error.c_str());
    QCOMPARE(ReadRecord(path, 0, 0x0006), base_id);
    QCOMPARE(ReadRecord(path, 1, 0x0006), update_id);
}

void NupDialogTest::publisherEdits_data() {
    QTest::addColumn<bool>("shifted");
    QTest::addColumn<bool>("clear");

    QTest::newRow("shifted-replace") << true << false;
    QTest::newRow("shifted-clear") << true << true;
    QTest::newRow("spec-replace") << false << false;
    QTest::newRow("spec-clear") << false << true;
}

void NupDialogTest::publisherEdits() {
    QFETCH(bool, shifted);
    QFETCH(bool, clear);
    const auto fixture =
        QFINDTESTDATA(shifted ? "shifted_base_update.nup" : "spec_base_update.nup");
    QVERIFY(!fixture.isEmpty());
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto path = temp.filePath(QStringLiteral("edited.nup"));
    QVERIFY(QFile::copy(fixture, path));
    const auto archive = std::filesystem::path(path.toStdU16String());
    QCOMPARE(ReadRecord(fixture, 0, 0x0006).size(), 40);

    ArchiveEditDialog dialog(ArchiveEditDialog::Format::Nup, archive,
                             FileSys::Nup::ProbeNupMetadata(archive));
    auto* publisher = dialog.findChild<QLineEdit*>(QStringLiteral("nupEditPublisher"));
    QVERIFY(publisher);
    publisher->selectAll();
    const auto text = clear ? QString{} : QStringLiteral("Edited publisher");
    if (clear) {
        QTest::keyClick(publisher, Qt::Key_Backspace);
    } else {
        QTest::keyClicks(publisher, text);
    }
    const auto edit = dialog.Edit();
    QVERIFY(edit.publisher == text.toStdString());
    std::string error;
    const auto result = FileSys::Nup::EditNupMetadata(archive, edit, &error);
    if (shifted) {
        QFile edited(path);
        QFile original(fixture);
        QVERIFY(edited.open(QIODevice::ReadOnly));
        QVERIFY(original.open(QIODevice::ReadOnly));
        QCOMPARE(edited.readAll(), original.readAll());
        QCOMPARE(result, FileSys::Nup::EditResult::InvalidSource);
    } else {
        QVERIFY2(result == FileSys::Nup::EditResult::Success, error.c_str());
        QCOMPARE(ReadRecord(path, 0, 0x0006).mid(8), text.toUtf8());
        QCOMPARE(ReadRecord(path, 0, 0x0007), ReadRecord(fixture, 0, 0x0007));
        QCOMPARE(ReadRecord(path, 1, 0x0007), ReadRecord(fixture, 1, 0x0007));
    }
}

void NupDialogTest::cropZoomNumberStaysInSyncWithSlider() {
    QImage image(128, 80, QImage::Format_ARGB32);
    image.fill(Qt::white);
    bool field_found = false;
    bool percent_suffix = false;
    int slider_after_number = -1;
    int number_after_slider = -1;
    QTimer timer;
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, &timer, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (dialog == nullptr) {
            return;
        }
        auto* slider = dialog->findChild<QSlider*>();
        QSpinBox* field = nullptr;
        for (auto* candidate : dialog->findChildren<QSpinBox*>()) {
            if (candidate->isVisible() &&
                candidate->accessibleName() == QStringLiteral("Zoom")) {
                field = candidate;
                break;
            }
        }
        if (slider == nullptr || field == nullptr) {
            dialog->reject();
            return;
        }
        field_found = true;
        percent_suffix = field->suffix() == QStringLiteral("%");
        field->setValue(230);
        slider_after_number = slider->value();
        slider->setValue(260);
        number_after_slider = field->value();
        dialog->reject();
    });
    timer.start();

    const auto crop = ChooseIconCrop(image, nullptr);
    QVERIFY(!crop.has_value());
    QVERIFY(field_found);
    QVERIFY(percent_suffix);
    QCOMPARE(slider_after_number, 230);
    QCOMPARE(number_after_slider, 260);
}

void NupDialogTest::sliderRestoreDoesNotTriggerOverride() {
    QSlider slider;
    slider.setRange(0, 100);
    QSpinBox spinbox;
    spinbox.setRange(0, 100);
    ConfigurationShared::LinkSliderToSpinBox(
        &slider, &spinbox,
        [](int value) { return value == 25 ? 88 : value; },
        [](int value) { return value == 88 ? 24 : value; });
    QSignalSpy actions(&slider, &QAbstractSlider::actionTriggered);

    slider.setValue(25);

    QCOMPARE(spinbox.value(), 88);
    QCOMPARE(slider.value(), 25);
    QCOMPARE(actions.count(), 0);
}

void NupDialogTest::sliderBindingPreservesLoadedValue() {
    QSlider slider;
    slider.setRange(0, 100);
    slider.setValue(25);
    QSpinBox spinbox;
    spinbox.setRange(0, 100);

    ConfigurationShared::LinkSliderToSpinBox(
        &slider, &spinbox,
        [](int value) { return value == 25 ? 88 : value; },
        [](int value) { return value == 88 ? 24 : value; },
        ConfigurationShared::SliderBindingInitialSource::Slider);

    QCOMPARE(spinbox.value(), 88);
    QCOMPARE(slider.value(), 25);

    QSlider double_slider;
    double_slider.setRange(0, 100);
    double_slider.setValue(25);
    QDoubleSpinBox double_spinbox;
    double_spinbox.setRange(0.0, 100.0);
    ConfigurationShared::LinkSliderToSpinBox(
        &double_slider, &double_spinbox,
        [](int value) { return value == 25 ? 88.0 : static_cast<double>(value); },
        [](double value) { return value == 88.0 ? 24 : static_cast<int>(value); },
        ConfigurationShared::SliderBindingInitialSource::Slider);

    QCOMPARE(double_spinbox.value(), 88.0);
    QCOMPARE(double_slider.value(), 25);
}

void NupDialogTest::offStepValueSurvivesSliderBinding() {
    QSlider slider;
    slider.setRange(0, 4);
    QDoubleSpinBox spinbox;
    spinbox.setDecimals(2);
    spinbox.setRange(0.0, 1.0);
    spinbox.setSingleStep(0.25);
    spinbox.setValue(0.30);

    ConfigurationShared::LinkSliderToSpinBox(
        &slider, &spinbox, [](int position) { return position * 0.25; },
        [](double value) { return static_cast<int>(std::lround(value / 0.25)); });

    QCOMPARE(spinbox.value(), 0.30);
    QCOMPARE(slider.value(), 1);
}

void NupDialogTest::integerSpinProxyUsesNormalizedSource() {
    QSlider slider;
    slider.setRange(0, 5);
    QSpinBox source;
    source.setRange(0, 10);
    source.setSingleStep(2);
    ConfigurationShared::LinkSliderToSpinBox(
        &slider, &source, [](int position) { return position * 2; },
        [](int value) { return (value + 1) / 2; });
    auto* field = Spotlight::SettingsPage::BindSpin(&source, false);
    auto* proxy = field->findChild<QSpinBox*>();
    QVERIFY(proxy);

    source.setValue(1);

    QCOMPARE(source.value(), 2);
    QCOMPARE(proxy->value(), 2);
}

void NupDialogTest::doubleSpinProxyUsesNormalizedSource() {
    QSlider slider;
    slider.setRange(0, 5);
    QDoubleSpinBox source;
    source.setRange(0.0, 10.0);
    source.setSingleStep(2.0);
    source.setDecimals(1);
    ConfigurationShared::LinkSliderToSpinBox(
        &slider, &source, [](int position) { return position * 2.0; },
        [](double value) { return static_cast<int>(std::lround(value / 2.0)); });
    auto* field = Spotlight::SettingsPage::BindSpin(&source, false);
    auto* proxy = field->findChild<QDoubleSpinBox*>();
    QVERIFY(proxy);

    source.setValue(1.0);

    QCOMPARE(source.value(), 2.0);
    QCOMPARE(proxy->value(), 2.0);
}

void NupDialogTest::postProcessingEditPersistsWhenSliderDoesNotMove() {
    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());

    const auto previous_shader_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::PostShaderDir);
    const auto previous_preset_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::PostPresetDir);
    const std::string previous_chain_setting = Settings::values.post_shader_chain.GetValue();
    const auto previous_entries = VideoCore::FxChain::Instance().Entries();
    const auto restore_eden_path = [](Common::FS::EdenPath kind,
                                      const std::filesystem::path& path) {
        std::vector<std::filesystem::path> created;
        for (auto current = path; !current.empty() && !std::filesystem::is_directory(current);
             current = current.parent_path()) {
            created.push_back(current);
        }
        std::error_code error;
        std::filesystem::create_directories(path, error);
        if (error) {
            return;
        }
        Common::FS::SetEdenPath(kind, path);
        for (const auto& directory : created) {
            error.clear();
            std::filesystem::remove(directory, error);
        }
    };
    const auto cleanup = qScopeGuard([&] {
        Settings::values.post_shader_chain.SetValue(previous_chain_setting);
        VideoCore::FxChain::Instance().SetEntries(previous_entries);
        restore_eden_path(Common::FS::EdenPath::PostShaderDir, previous_shader_dir);
        restore_eden_path(Common::FS::EdenPath::PostPresetDir, previous_preset_dir);
    });

    const auto temporary_root = std::filesystem::path(temporary.path().toStdU16String());
    const auto shader_dir = temporary_root / "post_shaders";
    const auto preset_dir = temporary_root / "post_presets";
    QVERIFY(std::filesystem::create_directories(shader_dir));
    QVERIFY(std::filesystem::create_directories(preset_dir));
    Common::FS::SetEdenPath(Common::FS::EdenPath::PostShaderDir, shader_dir);
    Common::FS::SetEdenPath(Common::FS::EdenPath::PostPresetDir, preset_dir);

    VideoCore::ReloadFxCatalog();
    const auto* effect = VideoCore::FindFxEffect("CartoonSoft.fx");
    QVERIFY(effect);
    QVERIFY(effect->Valid());

    VideoCore::FxChainEntry entry;
    entry.file = "CartoonSoft.fx";
    entry.technique = "CartoonSoft";
    VideoCore::FxChain::Instance().SetEntries({entry});
    VideoCore::FxChain::Instance().SetValue(0, "EdgeStrength", {0.32f, 0.0f, 0.0f, 0.0f});
    VideoCore::FxChain::Instance().StoreToSettings();

    ConfigurePostProcessing dialog;
    QDoubleSpinBox* field = nullptr;
    for (auto* candidate : dialog.findChildren<QDoubleSpinBox*>()) {
        if (candidate->accessibleName() == QStringLiteral("Edge Strength") &&
            candidate->property("spotlightBound").toBool()) {
            field = candidate;
            break;
        }
    }
    QVERIFY(field);
    field->setLocale(QLocale::c());
    QCOMPARE(field->cleanText(), QStringLiteral("0.320"));
    QCOMPARE(qRound(field->value() * 100), 32);
    QCOMPARE(VideoCore::FxChain::Instance().GetValue(0, "EdgeStrength")[0], 0.32f);

    field->setValue(0.31);

    QCOMPARE(qRound(field->value() * 100), 30);
    QCOMPARE(VideoCore::FxChain::Instance().GetValue(0, "EdgeStrength")[0], 0.30f);
    const auto saved_entries =
        VideoCore::ParseFxChain(Settings::values.post_shader_chain.GetValue());
    QCOMPARE(saved_entries.size(), size_t{1});
    QVERIFY(saved_entries[0].values.contains("EdgeStrength"));
    QCOMPARE(saved_entries[0].values.at("EdgeStrength")[0], 0.30f);
}

} // namespace

QTEST_MAIN(NupDialogTest)
#include "nup_dialog.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
