// A stack as sdbqm was, for the model's and the panel's tests: four accepted
// phases, four accepted fixes of phase 3 (q6psn one of them), q3ubf, a fix of
// phase 4, running, and the draft qr5m5, a fix of q6psn that runs after q3ubf.
// Nothing on disk: the views come from queue::stackReady and queue::panelView,
// as cortlandd's queue_list and the panel make them.
#pragma once
#include "queue.h"

#include <QJsonArray>
#include <QJsonObject>

struct NestedFixStack {
    queue::Stack stack;
    QList<queue::Item> items;

    NestedFixStack() {
        using S = queue::State;
        stack.id = "sdbqm";
        stack.title = "Show proof on the review card";
        add("qphs1", "Phase 1: Record the proof", S::Done);
        add("qphs2", "Phase 2: Serve the proof", S::Done);
        add("qphs3", "Phase 3: Show the proof card", S::Done);
        add("qphs4", "Phase 4: Document the proof card", S::Done);
        const QString three = "Fix: Phase 3: Show the proof card";
        add("qfxa1", three, S::Done, "qphs3", "The card keeps its old size when the window narrows.");
        add("qfxb2", three, S::Done, "qphs3", "Try it opens the link twice on a double click.");
        add("qfxc3", three, S::Done, "qphs3", "Escape leaves the card open. It should close it.");
        add("q6psn", three, S::Done, "qphs3", "A failed step shows as unknown on the card.");
        add("q3ubf", "Fix: Phase 4: Document the proof card", S::Running, "qphs4",
            "The docs name a setting that was renamed.");
        add("qr5m5", "Fix: " + three, S::Draft, "q6psn",
            "A failed step's output is cut off after one line. Show the last ten.");
    }
    void add(const QString& id, const QString& title, queue::State state, const QString& fixOf = {},
             const QString& spec = {}) {
        queue::Item it;
        it.id = id;
        it.title = title;
        it.state = state;
        it.stack = stack.id;
        it.fixOf = fixOf;
        it.body = spec;
        it.order = int(items.size()) + 1;
        if (!stack.items.isEmpty()) it.after = {stack.items.last()};
        if (!fixOf.isEmpty()) at(fixOf).fixes << id;
        items << it;
        stack.items << id;
        if (state == queue::State::Done) accept(id);
    }
    queue::Item& at(const QString& id) {
        for (queue::Item& it : items)
            if (it.id == id) return it;
        qFatal("no item %s", qPrintable(id));
    }
    void accept(const QString& id) {
        queue::Item& it = at(id);
        it.state = queue::State::Done;
        it.branch = "queue/" + id;
        it.acceptedCommit = QString(40, id.back());
        it.finished = "2026-12-14T10:00:00Z";
    }
    void drop(const QString& id) {
        at(id).state = queue::State::Dropped;
        at(id).finished = "2026-12-14T11:00:00Z";
    }
    queue::StackReady ready() const { return queue::stackReady(stack, items, "main"); }
    QJsonObject view() const {
        QJsonArray rows;
        for (const queue::Item* it : queue::panelOrder(items)) {
            QJsonObject o = queue::toJson(*it);
            o["file"] = "/tmp/fake-queue-repo/" + it->id + ".md";
            rows << o;
        }
        QJsonObject st{{"id", stack.id}, {"title", stack.title}, {"items", QJsonArray::fromStringList(stack.items)}};
        const queue::StackReady r = ready();
        if (r.ready || r.held) st[r.ready ? "ready" : "held"] = queue::stackReadyJson(r, items);
        return queue::panelView(rows, {st}, 0, "claude");
    }
};
