#include "StartPageView.h"

#include "CommandIds.h"
#include "ImageManager.h"
#include "MainFrm.h"
#include "Resources.h"
#include "Roblox.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QFileInfo>
#include <QFont>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QListWidgetItem>
#include <QPainter>
#include <QPushButton>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QVBoxLayout>
#include <algorithm>

namespace {

constexpr int placePathRole = Qt::UserRole + 1;

class RecentPlaceDelegate : public QStyledItemDelegate
{
public:
	using QStyledItemDelegate::QStyledItemDelegate;

	QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
	{
		QSize size = QStyledItemDelegate::sizeHint(option, index);
		size.setHeight(std::max(size.height(), 52));
		return size;
	}

	void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
	{
		QStyleOptionViewItem item(option);
		initStyleOption(&item, index);

		QStyle* style = item.widget ? item.widget->style() : QApplication::style();
		style->drawPrimitive(QStyle::PE_PanelItemViewItem, &item, painter, item.widget);

		bool enabled = (item.state & QStyle::State_Enabled) != 0;
		bool selected = (item.state & QStyle::State_Selected) != 0;
		QPalette::ColorGroup group = enabled ? QPalette::Normal : QPalette::Disabled;
		QPalette::ColorRole role = selected ? QPalette::HighlightedText : QPalette::Text;
		QColor textColor = item.palette.color(group, role);
		QColor detailColor = textColor;
		detailColor.setAlpha(160);

		QRect rect = item.rect.adjusted(10, 4, -10, -4);
		QIcon icon = qvariant_cast<QIcon>(index.data(Qt::DecorationRole));
		QRect iconRect(rect.left(), rect.top() + (rect.height() - 32) / 2, 32, 32);
		if (!icon.isNull()) {
			icon.paint(painter, iconRect, Qt::AlignCenter, enabled ? QIcon::Normal : QIcon::Disabled);
		}

		int textLeft = iconRect.right() + 12;
		int textWidth = rect.right() - textLeft;
		if (textWidth <= 0) {
			return;
		}

		QFont nameFont = item.font;
		nameFont.setBold(true);
		QFont detailFont = item.font;
		if (detailFont.pixelSize() > 0) {
			detailFont.setPixelSize(std::max(detailFont.pixelSize() - 2, 6));
		}
		else {
			detailFont.setPointSizeF(std::max(detailFont.pointSizeF() - 1.0, 6.0));
		}

		int nameHeight = rect.height() / 2;
		QRect nameRect(textLeft, rect.top(), textWidth, nameHeight);
		QRect detailRect(textLeft, rect.top() + nameHeight, textWidth, rect.height() - nameHeight);

		QString name =
			QFontMetrics(nameFont).elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideRight, nameRect.width());
		QString detail = QFontMetrics(detailFont)
							 .elidedText(index.data(placePathRole).toString(), Qt::ElideMiddle, detailRect.width());

		painter->save();
		painter->setFont(nameFont);
		painter->setPen(textColor);
		painter->drawText(nameRect, Qt::AlignLeft | Qt::AlignVCenter, name);
		painter->setFont(detailFont);
		painter->setPen(detailColor);
		painter->drawText(detailRect, Qt::AlignLeft | Qt::AlignVCenter, detail);
		painter->restore();
	}
};

} // namespace

CStartPageView::CStartPageView(QWidget* parent) : View(parent)
{
	setObjectName(QStringLiteral("StartPageView"));

	auto* layout = new QVBoxLayout(this);
	layout->setContentsMargins(32, 28, 32, 28);
	layout->setSpacing(10);

	auto* title = new QLabel(QStringLiteral("ROBLOX Studio"), this);
	QFont titleFont = title->font();
	titleFont.setPointSize(titleFont.pointSize() + 10);
	titleFont.setBold(true);
	title->setFont(titleFont);
	layout->addWidget(title);

	auto* subtitle = new QLabel(QStringLiteral("Create a new place or pick up where you left off."), this);
	subtitle->setWordWrap(true);
	layout->addWidget(subtitle);

	auto* actions = new QHBoxLayout;
	actions->setSpacing(8);

	auto* newButton = new QPushButton(QStringLiteral("New Place"), this);
	newButton->setIcon(ImageManager::instance().icon(ID_FILE_NEW));
	connect(newButton, &QPushButton::clicked, this, [this]() { theApp.mainFrame()->sendCommand(ID_FILE_NEW); });
	actions->addWidget(newButton);

	auto* openButton = new QPushButton(QStringLiteral("Open Place..."), this);
	openButton->setIcon(ImageManager::instance().icon(ID_FILE_OPEN));
	connect(openButton, &QPushButton::clicked, this, [this]() { theApp.mainFrame()->sendCommand(ID_FILE_OPEN); });
	actions->addWidget(openButton);
	actions->addStretch();
	layout->addLayout(actions);

	auto* line = new QFrame(this);
	line->setFrameShape(QFrame::HLine);
	line->setFrameShadow(QFrame::Sunken);
	layout->addWidget(line);

	auto* recentLabel = new QLabel(QStringLiteral("Recent Places"), this);
	QFont recentFont = recentLabel->font();
	recentFont.setPointSize(recentFont.pointSize() + 2);
	recentFont.setBold(true);
	recentLabel->setFont(recentFont);
	layout->addWidget(recentLabel);

	m_recentList = new QListWidget(this);
	m_recentList->setItemDelegate(new RecentPlaceDelegate(m_recentList));
	m_recentList->setSelectionBehavior(QAbstractItemView::SelectRows);
	m_recentList->setSelectionMode(QAbstractItemView::SingleSelection);
	connect(m_recentList, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) {
		openPlace(m_recentList->row(item));
	});
	layout->addWidget(m_recentList, 1);

	m_emptyLabel = new QLabel(
		QStringLiteral("No recent places yet. Create a new place or open an existing one to get started."), this
	);
	m_emptyLabel->setWordWrap(true);
	layout->addWidget(m_emptyLabel);

	auto* hint = new QLabel(QStringLiteral("Double-click a place to open it."), this);
	hint->setWordWrap(true);
	layout->addWidget(hint);
}

void CStartPageView::initialUpdate()
{
	View::initialUpdate();

	if (document()) {
		document()->setTitle(QStringLiteral("Start Page"));
	}
	refreshRecentPlaces();
}

void CStartPageView::activate(bool active, View* other)
{
	View::activate(active, other);

	if (active) {
		refreshRecentPlaces();
	}
}

void CStartPageView::refreshRecentPlaces()
{
	m_recentList->clear();

	std::vector<QString> paths = theApp.recentFilePaths();
	std::vector<QString> names = theApp.recentFileDisplayNames();
	QIcon icon = ImageManager::instance().icon(ID_VIEW_START_PAGE);
	if (icon.isNull()) {
		icon = QIcon(Resources::pngPath(QStringLiteral("new_document_32")));
	}

	for (size_t i = 0; i < paths.size(); i++) {
		QString name = i < names.size() && !names[i].isEmpty() ? names[i] : QFileInfo(paths[i]).fileName();
		auto* item = new QListWidgetItem(m_recentList);
		item->setText(name);
		item->setData(placePathRole, paths[i]);
		item->setIcon(icon);
		item->setSizeHint(QSize(0, 52));
		item->setToolTip(paths[i]);

		if (!QFileInfo::exists(paths[i])) {
			item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
			item->setToolTip(QStringLiteral("%1\nFile not found").arg(paths[i]));
		}
	}

	bool empty = m_recentList->count() == 0;
	m_recentList->setVisible(!empty);
	m_emptyLabel->setVisible(empty);
}

void CStartPageView::openPlace(int row)
{
	if (row < 0 || row >= m_recentList->count()) {
		return;
	}

	theApp.openRecentFile(static_cast<unsigned>(row));
	refreshRecentPlaces();
}
