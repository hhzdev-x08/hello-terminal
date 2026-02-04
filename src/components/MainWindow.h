#pragma once
#include <QMainWindow>


class FileTreeWidget;
class TerminalWidget;


class MainWindow : public QMainWindow {
Q_OBJECT
public:
MainWindow(QWidget* parent = nullptr);
private:
FileTreeWidget* m_fileTree;
TerminalWidget* m_terminal;
};