#include "MainWindow.h"
#include "FileTreeWidget.h"
#include "TerminalWidget.h"


#include <QSplitter>
#include <QVBoxLayout>
#include <QShortcut>
#include <QKeySequence>


MainWindow::MainWindow(QWidget* parent)
: QMainWindow(parent)
{
QWidget* central = new QWidget(this);
setCentralWidget(central);


auto* layout = new QVBoxLayout(central);
layout->setContentsMargins(4,4,4,4);


// Use a vertical splitter: top = file tree, bottom = terminal
auto* splitter = new QSplitter(Qt::Vertical, central);


m_fileTree = new FileTreeWidget(splitter);
m_terminal = new TerminalWidget(splitter);


splitter->addWidget(m_fileTree);
splitter->addWidget(m_terminal);


// Start with terminal hidden (set minimal size to 0).
m_terminal->hide();


layout->addWidget(splitter);


// Shortcuts
auto* toggleTerminal = new QShortcut(QKeySequence("Ctrl+`"), this);
connect(toggleTerminal, &QShortcut::activated, [this](){
if (m_terminal->isVisible()) m_terminal->hide();
else {
m_terminal->show();
m_terminal->setFocusToInput();
}
});


setWindowTitle("Qt6 FileTree + Integrated Terminal");
}