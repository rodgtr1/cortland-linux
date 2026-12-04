#pragma once

#include "terminalview.h"

#include <QObject>
#include <QString>

#include <functional>

// Decision 3 (docs/cortlandd.md, Step 4c): the focused pane of the active
// window owns its session's PTY size. A pane opened here (Open here, a
// reopened session, a new tab) is focused before it has attached, so the
// daemon has nothing to promote when the pane-change focus update arrives;
// this says it again once the pane is running.
namespace sizeclaim {

struct Hooks {
    std::function<bool()> windowActive;
    std::function<QString()> currentPaneId;
    std::function<void(const QString& paneId)> sendFocus;
};

// Whether a pane that just started running should claim its session's size.
inline bool shouldClaim(bool running, bool windowActive, const QString& paneId, const QString& currentPaneId) {
    return running && windowActive && !paneId.isEmpty() && paneId == currentPaneId;
}

inline void claimWhenAttached(TerminalView* view, QObject* context, Hooks hooks) {
    QObject::connect(view, &TerminalView::runningChanged, context, [view, hooks = std::move(hooks)] {
        if (shouldClaim(view->running(), hooks.windowActive(), view->paneId(), hooks.currentPaneId()))
            hooks.sendFocus(view->paneId());
    });
}

}  // namespace sizeclaim
