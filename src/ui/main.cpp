#include "main_window.h"

#include <QApplication>
#include <QLibraryInfo>
#include <QLocale>
#include <QPalette>
#include <QStyleHints>
#include <QTranslator>

int main(int argc, char *argv[]) {
    QApplication app(argc, argv);
    app.setApplicationName("制陶仿真实验室");
    app.setStyle("Fusion");
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    app.styleHints()->setColorScheme(Qt::ColorScheme::Light);
#endif
    QPalette lightPal;
    lightPal.setColor(QPalette::Window, QColor("#f2f6f5"));
    lightPal.setColor(QPalette::WindowText, QColor("#233b42"));
    lightPal.setColor(QPalette::Base, QColor("#ffffff"));
    lightPal.setColor(QPalette::AlternateBase, QColor("#f7faf9"));
    lightPal.setColor(QPalette::Text, QColor("#233b42"));
    lightPal.setColor(QPalette::Button, QColor("#ffffff"));
    lightPal.setColor(QPalette::ButtonText, QColor("#233b42"));
    lightPal.setColor(QPalette::Highlight, QColor("#168174"));
    lightPal.setColor(QPalette::HighlightedText, QColor("#ffffff"));
    app.setPalette(lightPal);
    QLocale::setDefault(QLocale(QLocale::Chinese,QLocale::China));
    QTranslator translator;
    if (translator.load("qtbase_zh_CN", QLibraryInfo::path(QLibraryInfo::TranslationsPath)))
        app.installTranslator(&translator);
    QFont font("Microsoft YaHei UI");
    font.setPixelSize(13);
    app.setFont(font);
    app.setStyleSheet(R"(
        QWidget { color: #233b42; }
        QMainWindow, QTabWidget::pane { background: #f2f6f5; border: none; }
        QWidget#sidebar, QWidget#settings, QTabBar, QScrollArea#parameters { background: white; }
        QWidget#sidebar { border-right: 1px solid #dce5e4; }
        QLabel#brand { font-size: 19px; font-weight: bold; color: #164c4c; }
        QLabel#section { font-size: 14px; font-weight: bold; color: #16695f; padding-top: 5px; }
        QLabel#hint { font-size: 12px; color: #62787c; }
        QScrollArea, QAbstractScrollArea { border: none; background: transparent; }
        QTabBar::tab { background: white; padding: 15px 22px; color: #566c71; font-size: 15px;
                       border-bottom: 3px solid white; }
        QTabBar::tab:selected { color: #0e7166; font-weight: bold; border-bottom-color: #128578; }
        QTabBar::tab:hover { background: #eaf5f1; }
        QLineEdit, QAbstractSpinBox, QComboBox, QPushButton {
            background: white; border: 1px solid #cfdbda; border-radius: 6px;
            padding: 4px 7px; min-height: 21px; selection-background-color: #168174;
        }
        QAbstractSpinBox QLineEdit { min-height: 0; padding: 0; border: none; background: transparent; }
        QComboBox { padding-right: 18px; }
        QComboBox::drop-down { width: 22px; }
        QLineEdit:focus, QAbstractSpinBox:focus, QComboBox:focus { border-color: #168174; }
        QPushButton { padding: 5px 12px; font-weight: bold; }
        QPushButton:hover { background: #eff8f6; border-color: #138174; }
        QPushButton:pressed { background: #ddefe9; }
        QPushButton#primary { color: white; border-color: #0f766a; background: #0f766a; }
        QPushButton#primary:hover { background: #095e55; }
        QPushButton#danger { color: #b14c36; }
        QPushButton:disabled, QPushButton#danger:disabled, QPushButton#primary:disabled,
        QLineEdit:disabled, QAbstractSpinBox:disabled, QComboBox:disabled {
            color: #90a09f; background: #f3f6f5; border-color: #e2e9e8;
        }
        QTableWidget, QHeaderView, QComboBox QAbstractItemView { font-size: 13px; }
        QComboBox QAbstractItemView {
            background: white; color: #233b42; border: 1px solid #cfdbda;
            outline: 0; padding: 3px;
            selection-background-color: #d8eee8; selection-color: #0e7166;
        }
        QComboBox QAbstractItemView::item { padding: 5px 8px; min-height: 22px; }
        QTableWidget { background: white; alternate-background-color: #f7faf9;
                       selection-background-color: #d8eee8; selection-color: #154a47; }
        QHeaderView::section { background: #e2eeec; border: none; font-weight: bold; padding: 8px; }
        QToolTip { background: #203e42; color: white; padding: 5px; border: none; }
    )");
    pottery::MainWindow window;
    window.show();
    return app.exec();
}
