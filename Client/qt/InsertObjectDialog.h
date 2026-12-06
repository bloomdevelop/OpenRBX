#ifndef INSERTOBJECTDIALOG_H
#define INSERTOBJECTDIALOG_H

#include "Dialog.h"

#include <QStringList>

class QListWidget;

class CInsertObjectDialog : public CDialog
{
public:
	CInsertObjectDialog(QWidget* pParent = nullptr);
	~CInsertObjectDialog() override;

	QString m_className;

protected:
	bool OnInitDialog() override;
	void OnOK() override;

private:
	void filterClasses(const QString& text);

	QStringList m_classNames;
	QListWidget* m_classList = nullptr;
};

#endif // INSERTOBJECTDIALOG_H
