#pragma once
#include <QWidget>


class QFileSystemModel;
class QTreeView;


class FileTreeWidget : public QWidget {
Q_OBJECT
public:
explicit FileTreeWidget(QWidget* parent = nullptr);
private:
QFileSystemModel* m_model;
QTreeView* m_view;
};