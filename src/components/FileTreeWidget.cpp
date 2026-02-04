#include "FileTreeWidget.h"
#include <QFileSystemModel>
#include <QTreeView>
#include <QVBoxLayout>
#include <QHeaderView>
#include <QDir>


FileTreeWidget::FileTreeWidget(QWidget* parent)
: QWidget(parent)
{
auto* layout = new QVBoxLayout(this);
layout->setContentsMargins(0,0,0,0);


m_model = new QFileSystemModel(this);
m_model->setRootPath(QDir::currentPath());


m_view = new QTreeView(this);
m_view->setModel(m_model);
m_view->setRootIndex(m_model->index(QDir::currentPath()));
m_view->header()->setSectionResizeMode(QHeaderView::ResizeToContents);


layout->addWidget(m_view);
}