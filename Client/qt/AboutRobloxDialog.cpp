#include "AboutRobloxDialog.h"

#include "Roblox.h"

#include <G3D/System.h>
#include <GL/gl.h>
#include <QOpenGLContext>
#include <string>

static const unsigned aboutTemplateId = 117;
static const unsigned aboutHtmlResourceId = 118;

CAboutRobloxDialog::CAboutRobloxDialog(QWidget* parent)
	: CRobloxDHtmlDialog(aboutTemplateId, aboutHtmlResourceId, parent)
{
}

void CAboutRobloxDialog::OnDocumentComplete()
{
	closeOnClick("ButtonOK", IDOK);

	setElementHtml("Version", QString::fromStdString(theApp.version()));

	std::string systemInfo;
	G3D::System::describeSystem(systemInfo);
	setElementHtml("systemInfo", QString::fromStdString(systemInfo));

	const QOpenGLContext* glContext = QOpenGLContext::currentContext();
	if (glContext && glContext->isValid()) {
		auto glString = [](GLenum name) -> std::string {
			const char* value = reinterpret_cast<const char*>(glGetString(name));
			return value ? std::string(value) : std::string();
		};
		const std::string vendor = glString(GL_VENDOR);
		const std::string renderer = glString(GL_RENDERER);
		if (!vendor.empty() && !renderer.empty()) {
			setElementHtml("glVersion", QString::fromStdString(glString(GL_VERSION)));
			setElementHtml("driverVersion", QString::fromStdString(renderer));
			setElementHtml("vendor", QString::fromStdString(vendor));
			setElementHtml("renderer", QString::fromStdString(renderer));
		}
		else {
			hideElement("glInfo");
		}
	}
	else {
		hideElement("glInfo");
	}
}
