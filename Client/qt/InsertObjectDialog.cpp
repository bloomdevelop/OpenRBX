#include "InsertObjectDialog.h"

#include "util/object.h"

#include <QListWidget>
#include <QLineEdit>

static const int searchEditId = 1000;
static const int classListId = 1001;

CInsertObjectDialog::CInsertObjectDialog(QWidget* pParent) : CDialog(107, pParent), m_className("")
{
}

CInsertObjectDialog::~CInsertObjectDialog() = default;

bool CInsertObjectDialog::OnInitDialog()
{
	m_classList = qobject_cast<QListWidget*>(GetDlgItem(classListId));
	for (const std::string& name : RBX::AbstractFactoryProduct<RBX::Instance>::getCreatableClassNames()) {
		m_classNames.append(QString::fromStdString(name));
	}
	m_classNames.sort(Qt::CaseInsensitive);

	QLineEdit* search = qobject_cast<QLineEdit*>(GetDlgItem(searchEditId));
	connect(search, &QLineEdit::textChanged, this, &CInsertObjectDialog::filterClasses);
	connect(search, &QLineEdit::returnPressed, this, [this]() { OnOK(); });
	connect(m_classList, &QListWidget::itemDoubleClicked, this, [this]() { OnOK(); });

	filterClasses(QString());
	if (!m_className.isEmpty()) {
		const QList<QListWidgetItem*> matches =
			m_classList->findItems(m_className, Qt::MatchExactly | Qt::MatchCaseSensitive);
		if (!matches.isEmpty()) {
			m_classList->setCurrentItem(matches.first());
		}
	}

	search->setFocus();
	return CDialog::OnInitDialog();
}

void CInsertObjectDialog::filterClasses(const QString& text)
{
	QString selected = m_classList->currentItem() ? m_classList->currentItem()->text() : QString();
	m_classList->clear();
	for (const QString& name : m_classNames) {
		if (name.contains(text, Qt::CaseInsensitive)) {
			m_classList->addItem(name);
		}
	}

	const QList<QListWidgetItem*> matches =
		m_classList->findItems(selected, Qt::MatchExactly | Qt::MatchCaseSensitive);
	if (!matches.isEmpty()) {
		m_classList->setCurrentItem(matches.first());
	}
	else if (m_classList->count() > 0) {
		m_classList->setCurrentRow(0);
	}
}

void CInsertObjectDialog::OnOK()
{
	QListWidgetItem* item = m_classList ? m_classList->currentItem() : nullptr;
	if (item == nullptr || !isVisible()) {
		return;
	}
	m_className = item->text();
	CDialog::OnOK();
}
