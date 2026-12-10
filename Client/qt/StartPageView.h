#ifndef STARTPAGEVIEW_H
#define STARTPAGEVIEW_H

#include "DocView.h"

#include <QListWidget>

class QLabel;
class QStyledItemDelegate;

class CStartPageView : public View
{
public:
	explicit CStartPageView(QWidget* parent = nullptr);

	void initialUpdate() override;
	void activate(bool active, View* other) override;

private:
	void refreshRecentPlaces();
	void openPlace(int row);

	QListWidget* m_recentList = nullptr;
	QLabel* m_emptyLabel = nullptr;
};

#endif // STARTPAGEVIEW_H
