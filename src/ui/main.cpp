#include <QApplication>
#include <QLabel>

// TODO(左恒健): 按 docs/接口文档与任务说明.md 5.3 节替换为完整 MainWindow
int main(int argc, char *argv[]) {
    QApplication app(argc, argv);
    QLabel label(QStringLiteral("多道程序缓冲区协同操作仿真与调度分析系统（UI 骨架占位）"));
    label.resize(520, 120);
    label.setAlignment(Qt::AlignCenter);
    label.show();
    return app.exec();
}
