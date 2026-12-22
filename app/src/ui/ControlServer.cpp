#include <QElapsedTimer>
#include <QKeySequence>
#include <QKeyEvent>
#include <QNativeGestureEvent>
#include "ui/ControlServer.h"
#include "ui/InAppDrag.h"
#include "ui/App.h"
#include "ui/Theme.h"
#include "ui/MainWindow.h"
#include "ui/MixerPanel.h"
#include "ui/ProcessorPicker.h"
#include "License.h"
#include <QPlainTextEdit>
#include <QLineEdit>
#include <QListWidget>
#include <QToolButton>
#include "ui/PianoRollPanel.h"
#include "ui/PlaylistPanel.h"
#include "ui/ProjectSamplesPanel.h"
#include "ui/BrowserPanel.h"
#include "ui/PluginWindow.h"
#include "ui/ChannelRackPanel.h"
#include "audio/RenderEngine.h"
#include <QLocalSocket>
#include <QScreen>
#include <QStandardPaths>
#include <QTimer>
#include <QDir>
#include <QApplication>
#include <QDropEvent>
#include <QDragEnterEvent>
#include <QUrl>
#include <QMimeData>
#include <QAbstractItemView>
#include <QTreeView>
#include <QComboBox>
#include <QMenu>
#include <QInputDialog>
#include <QMouseEvent>
#include <QWheelEvent>

namespace mt {

// Simulated input for the UI test: press at 'from', 'moves' steps towards 'to' (sent even when they are equal: some views
// react to the move itself), release at 'to'. A click is a drag with no moves.
static void sendDrag(
    QWidget* w, QPoint from, QPoint to, int moves = 1, Qt::MouseButton b = Qt::LeftButton, Qt::KeyboardModifiers mods = {}) {
    QMouseEvent pr(QEvent::MouseButtonPress, from, w->mapToGlobal(from), b, b, mods);
    QCoreApplication::sendEvent(w, &pr);
    for (int i = 1; i <= moves; ++i) {
        QPoint q = from + (to - from) * i / moves;
        QMouseEvent mv(QEvent::MouseMove, q, w->mapToGlobal(q), b, b, mods);
        QCoreApplication::sendEvent(w, &mv);
    }
    QMouseEvent rl(QEvent::MouseButtonRelease, to, w->mapToGlobal(to), b, Qt::NoButton, mods);
    QCoreApplication::sendEvent(w, &rl);
}
static void sendPinch(QWidget* w, double value) {   // trackpad pinch at the centre of w
    QPointF pt(w->width() / 2.0, w->height() / 2.0);
    QNativeGestureEvent g(Qt::ZoomNativeGesture, QPointingDevice::primaryPointingDevice(), 2, pt, pt, w->mapToGlobal(pt), value, QPointF());
    QCoreApplication::sendEvent(w, &g);
}

QString ControlServer::socketPath() {
    QString env = qEnvironmentVariable("MT_CONTROL_SOCKET");
    if (!env.isEmpty()) return env; /* tests: a private socket so they never talk to the user's instance */
    QString d = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (d.isEmpty()) d = QDir::tempPath();
    return d + "/vybrant.sock";
}

ControlServer::ControlServer(App& app, MainWindow& win, QObject* parent)
    : QObject(parent)
    , m_app(app)
    , m_win(win) {
    // don't steal the socket from another running instance (e.g. an offscreen test run next to the real app)
    QString path = socketPath();
    {
        QLocalSocket probe;
        probe.connectToServer(path);
        if (probe.waitForConnected(200)) {
            probe.disconnectFromServer();
            path = path.left(path.size() - 5) + "-" + QString::number(QCoreApplication::applicationPid()) + ".sock";
        } else QLocalServer::removeServer(path);
    }
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    if (!m_server.listen(path)) return;
    connect(&m_server, &QLocalServer::newConnection, this, [this] {
        while (auto* s = m_server.nextPendingConnection()) {
            connect(s, &QLocalSocket::readyRead, this, [this, s] {
                while (s->canReadLine()) {
                    QString reply = handle(QString::fromUtf8(s->readLine()).trimmed());
                    s->write((reply + "\n").toUtf8());
                    s->flush();
                }
            });
            connect(s, &QLocalSocket::disconnected, s, &QObject::deleteLater);
        }
    });
}

QString ControlServer::handle(const QString& line) {
    QStringList a = line.split(' ', Qt::SkipEmptyParts);
    if (a.isEmpty()) return "err empty";
    QString c = a[0].toLower();
    if (c == "ping") return "pong";
    if (c == "play") {
        m_app.play();
        return "ok";
    }
    if (c == "stop") {
        m_app.stop();
        return "ok";
    }
    if (c == "note" && a.size() >= 2) {
        int p = a[1].toInt();
        int ms = a.size() > 2 ? a[2].toInt() : 300;
        m_app.noteOn(p, 0.9f);
        QTimer::singleShot(ms, &m_app, [this, p] { m_app.noteOff(p); });
        return "ok";
    }
    if (c == "select" && a.size() >= 2) {
        int idx = a[1].toInt();
        auto& ch = m_app.project().channels;
        if (idx < 0 || idx >= (int)ch.size()) return "err no such channel";
        m_app.selectChannel(ch[idx].id);
        if (a.size() > 2 && a[2] == "roll") m_win.pianoRoll()->showChannel(ch[idx].id);   // select <n> roll: the piano roll shows it too
        return "ok";
    }
    if (c == "channels") {
        QStringList l;
        for (auto& ch : m_app.project().channels) l << ch.name;
        return l.join(" | ");
    }
    if (c == "pos") return QString::number(m_app.engine().positionTicks(), 'f', 0);
    if (c == "bpm") return QString::number(m_app.engine().transport().bpm, 'f', 2);
    if (c == "stats")
        return QString("device=%1 playing=%2 xruns=%3 sr=%4 cpu=%5")
            .arg(m_app.engine().deviceRunning())
            .arg(m_app.engine().isPlaying())
            .arg(m_app.engine().xruns())
            .arg(m_app.engine().sampleRate())
            .arg(m_app.engine().cpuLoad(), 0, 'f', 3);
    if (c == "screenshot" && a.size() >= 2) { return m_win.saveScreenshot(a[1]) ? "ok" : "err"; }
    if (c == "editor") {
        auto& ch = m_app.project().channels;
        if (ch.empty()) return "err no channels";
        int idx = a.size() > 1 ? a[1].toInt() : (int)ch.size() - 1;
        if (idx < 0 || idx >= (int)ch.size()) return "err index";
        m_win.openEditor(ch[idx].id);
        return "ok";
    }
    if (c == "sample" && a.size() >= 3) {
        auto& ch = m_app.project().channels;
        int idx = a[1].toInt();
        if (idx < 0 || idx >= (int)ch.size()) return "err index";
        m_app.setChannelSample(ch[idx].id, a[2]);
        return "ok";
    }
    if (c == "action" && a.size() >= 2) {
        if (auto* act = m_app.commands().action(a[1])) {
            act->trigger();
            return "ok";
        }
        return "err no such action";
    }
    if (c == "params") {
        if (m_app.project().channels.empty()) return "err";
        auto* pr = m_app.processor(m_app.project().channels.back().id);
        if (!pr) return "err no processor";
        QStringList l;
        auto& ps = pr->params();
        int n = std::min(ps.count(), a.size() > 1 ? a[1].toInt() : 40);
        for (int i = 0; i < n; ++i)
            l << QString("%1:%2=%3").arg(i).arg(QString::fromStdString(ps.desc(i).name)).arg(ps.getNormalized(ps.desc(i).id), 0, 'f', 3);
        return l.join(" | ");
    }
    if (c == "param" && a.size() >= 3) {
        if (m_app.project().channels.empty()) return "err";
        Id owner = m_app.project().channels.back().id;
        auto* pr = m_app.processor(owner);
        if (!pr) return "err no processor";
        auto& ps = pr->params();
        int idx = -1;
        for (int i = 0; i < ps.count(); ++i)
            if (QString::fromStdString(ps.desc(i).name).compare(a[1], Qt::CaseInsensitive) == 0 || QString::number(i) == a[1]) {
                idx = i;
                break;
            }
        if (idx < 0) return "err no such param";
        m_app.setProcessorParam(owner, ps.desc(idx).id, a[2].toFloat(), true);
        return "ok";
    }
    if (c == "theme" && a.size() >= 2) {
        if (const theme::Palette* t = theme::preset(a[1])) {
            theme::applyTheme(*t);
            return "ok " + t->name;
        }
        return "err no such theme";
    }
    if (c == "route" && a.size() >= 3) {
        auto& tr = m_app.project().mixerTracks;
        int i = a[1].toInt(), j = a[2].toInt();
        if (i < 0 || j < 0 || i >= (int)tr.size() || j >= (int)tr.size()) return "err index";
        m_app.routeTrack(tr[i].id, tr[j].id);
        return "ok";
    }
    if (c == "send" && a.size() >= 3) {
        auto& tr = m_app.project().mixerTracks;
        int i = a[1].toInt(), j = a[2].toInt();
        if (i < 0 || j < 0 || i >= (int)tr.size() || j >= (int)tr.size()) return "err index";
        m_app.addSend(tr[i].id, tr[j].id, a.size() > 3 && a[3] == "sc");
        return "ok";
    }
    if (c == "mixsel" && a.size() >= 2) {
        auto& tr = m_app.project().mixerTracks;
        int i = a[1].toInt();
        if (i < 0 || i >= (int)tr.size()) return "err index";
        m_win.mixer()->selectTrack(tr[i].id);
        return "ok";
    }
    if (c == "scale" && a.size() >= 3) {
        m_win.pianoRoll()->view()->setScale(a[1].toInt(), a[2].toInt());
        return "ok";
    }
    if (c == "notes" && a.size() >= 5) {
        auto& ch = m_app.project().channels;
        int idx = a[1].toInt();
        if (idx < 0 || idx >= (int)ch.size()) return "err index";
        Id cid = ch[idx].id;
        int pitch = a[2].toInt(), count = a[3].toInt();
        Tick len = a[4].toLongLong();
        float vel = a.size() > 5 ? a[5].toFloat() : 0.9f;   // notes <channel> <pitch> <count> <length> [velocity]
        Id pid = m_app.project().selectedPatternId;
        m_app.edit<Pattern>(pid, "test notes", [cid, pitch, count, len, vel](Pattern& pat) {
            pat.ensureChannel(cid);
            auto* d = pat.channelData(cid);
            for (int i = 0; i < count; ++i) {
                Note n;
                n.id = 80000 + pitch * 1000 + i;   // unique per pitch: chords stack several calls
                n.pitch = pitch;
                n.start = (Tick)i * len;
                n.duration = len;
                n.velocity = vel;
                d->notes.push_back(n);
            }
        });
        if (!m_app.project().playlistTracks.empty()) m_app.addPatternClip(m_app.project().playlistTracks.front().id, pid, 0);
        return "ok";
    }
    if (c == "render" && a.size() >= 2) {
        RenderOptions o;
        o.path = a[1];
        o.format = "wav";
        o.songMode = true;
        o.tailSeconds = 0.5;
        QString err;
        bool ok = m_app.exportAudio(o, nullptr, &err);
        return ok ? "ok" : "err " + err;
    }
    if (c == "preview" && a.size() >= 2) {
        m_app.previewFile(a[1]);
        return "ok";
    }
    if (c == "previewstate") {
        auto b = m_app.previewBuffer();
        if (!b) return "none";
        return QString("failed=%1 done=%2 available=%3 frames=%4 playing=%5 firstAudio=%6ms")
            .arg(b->failed.load())
            .arg(b->done.load())
            .arg(b->available.load())
            .arg(b->frames)
            .arg(m_app.engine().previewPlaying())
            .arg(b->firstAudioUs.load() < 0 ? -1.0 : (b->firstAudioUs.load() - b->createdUs) / 1000.0, 0, 'f', 1);
    }
    if (c == "stoppreview") {
        m_app.stopPreview();
        return "ok";
    }
    if (c == "droptest" && a.size() >= 2) {   // simulate a browser drop of a file on the rack (view or panel)
        auto* md = new QMimeData();
        md->setUrls({QUrl::fromLocalFile(a[1])});
        setDropItem(md, "audio|" + a[1]);
        QWidget* target = a.size() > 2 && a[2] == "panel" ? (QWidget*)m_win.rackPanel() : (QWidget*)m_win.rackPanel()->view();
        QPointF pos(target->width() / 2.0, target->height() - 5.0);
        QDragEnterEvent en(pos.toPoint(), Qt::CopyAction, md, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(target, &en);
        QDragMoveEvent mv(pos.toPoint(), Qt::CopyAction, md, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(target, &mv);
        QDropEvent dr(pos, Qt::CopyAction, md, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(target, &dr);
        delete md;
        return QString("enter=%1 move=%2 drop=%3 channels=%4")
            .arg(en.isAccepted())
            .arg(mv.isAccepted())
            .arg(dr.isAccepted())
            .arg(m_app.project().channels.size());
    }
    if (c == "browserdrop" && a.size() >= 3) {   // a file manager drag dropped on a browser row: browserdrop <row text> [shift] <path>...
        const bool shift = a[2] == "shift";   // a Shift-drag proposes a move
        auto* tree = m_win.browser()->findChild<QTreeView*>();
        auto hits = tree->model()->match(tree->model()->index(0, 0), Qt::DisplayRole, a[1], 1, Qt::MatchExactly | Qt::MatchRecursive);
        if (hits.isEmpty()) return "err no row " + a[1];
        tree->scrollTo(hits.first());
        auto* md = new QMimeData();
        QList<QUrl> urls;
        for (int i = shift ? 3 : 2; i < a.size(); ++i) urls << QUrl::fromLocalFile(a[i]);
        md->setUrls(urls);
        QPoint pos = tree->visualRect(hits.first()).center();
        QDragEnterEvent en(
            pos, Qt::CopyAction | Qt::MoveAction | Qt::LinkAction, md, Qt::LeftButton, shift ? Qt::ShiftModifier : Qt::NoModifier);
        QCoreApplication::sendEvent(tree->viewport(), &en);
        QDragMoveEvent mv(
            pos, Qt::CopyAction | Qt::MoveAction | Qt::LinkAction, md, Qt::LeftButton, shift ? Qt::ShiftModifier : Qt::NoModifier);
        QCoreApplication::sendEvent(tree->viewport(), &mv);
        QDropEvent dr(
            QPointF(pos), Qt::CopyAction | Qt::MoveAction | Qt::LinkAction, md, Qt::LeftButton, shift ? Qt::ShiftModifier : Qt::NoModifier);
        QCoreApplication::sendEvent(tree->viewport(), &dr);
        delete md;
        const char* act = dr.dropAction() == Qt::CopyAction ? "copy" : dr.dropAction() == Qt::MoveAction ? "move" : "other";
        return QString("enter=%1 move=%2 drop=%3 action=%4").arg(en.isAccepted()).arg(mv.isAccepted()).arg(dr.isAccepted()).arg(act);
    }
    if (c == "prclick" && a.size() >= 3) {   // click a piano-roll cell: prclick <tick> <pitch> [right]
        auto* v = m_win.pianoRoll()->view();
        QPoint pt = v->debugPoint(a[1].toLongLong(), a[2].toInt());
        sendDrag(v, pt, pt, 0, a.size() > 3 && a[3] == "right" ? Qt::RightButton : Qt::LeftButton);
        return QString("ok %1,%2").arg(pt.x()).arg(pt.y());
    }
    if (c == "prdrag" && a.size() >= 5) {   // drag in the piano roll: prdrag <tick> <pitch> <toTick> <toPitch> [xoffset of the press]
        auto* v = m_win.pianoRoll()->view();
        QPoint p1 = v->debugPoint(a[1].toLongLong(), a[2].toInt()) + QPoint(a.size() > 5 ? a[5].toInt() : 0, 0),
               p2 = v->debugPoint(a[3].toLongLong(), a[4].toInt());
        sendDrag(v, p1, p2, 4);
        return "ok";
    }
    if (c == "prwheel" && a.size() >= 2) {   // vertical wheel over the piano-roll grid: prwheel <ticks> [alt]
        auto* v = m_win.pianoRoll()->view();
        int n = a[1].toInt();
        QPointF pt(v->width() / 2.0, v->height() / 2.0);
        Qt::KeyboardModifiers mods = a.size() > 2 && a[2] == "alt" ? Qt::AltModifier : Qt::NoModifier;
        for (int i = 0; i < std::abs(n); ++i) {
            QWheelEvent w(pt, v->mapToGlobal(pt), QPoint(), QPoint(0, n > 0 ? 120 : -120), Qt::NoButton, mods, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(v, &w);
        }
        return v->debugScroll();
    }
    if (c == "prmouse" && a.size() >= 5) {   // raw left drag in the piano roll: prmouse <x> <y> <toX> <toY> [mods: c s a]
        auto* v = m_win.pianoRoll()->view();
        QPoint p1(a[1].toInt(), a[2].toInt()), p2(a[3].toInt(), a[4].toInt());
        QString m = a.size() > 5 ? a[5] : QString();
        Qt::KeyboardModifiers mods = (m.contains('c') ? Qt::ControlModifier : Qt::NoModifier) |
            (m.contains('s') ? Qt::ShiftModifier : Qt::NoModifier) | (m.contains('a') ? Qt::AltModifier : Qt::NoModifier);
        sendDrag(v, p1, p2, 4, Qt::LeftButton, mods);
        return v->debugScroll();
    }
    if (c == "prpinch" && a.size() >= 2) {   // trackpad pinch over the piano roll: prpinch <value>
        auto* v = m_win.pianoRoll()->view();
        sendPinch(v, a[1].toDouble());
        return v->debugScroll();
    }
    if (c == "prinfo") return m_win.pianoRoll()->view()->debugScroll();
    if (c == "prchords" && a.size() >= 2)
        return m_win.pianoRoll()->view()->debugChordOptions(a[1].toInt()).join(" | ");   // prchords <chord, -1 = next>
    if (c == "prchordpick" && a.size() >= 3) return m_win.pianoRoll()->view()->debugChordPick(a[1].toInt(), a[2].toInt()) ? "ok" : "err";
    if (c == "rackclick" && a.size() >= 3) {   // click a rack step cell: rackclick <row> <step> [right]
        auto* v = m_win.rackPanel()->view();
        QPoint pt = v->debugStepPoint(a[1].toInt(), a[2].toInt());
        sendDrag(v, pt, pt, 0, a.size() > 3 && a[3] == "right" ? Qt::RightButton : Qt::LeftButton);
        return "ok";
    }
    if (c == "patdata") {   // dump the selected pattern's per-channel steps / notes
        Pattern* p = m_app.project().pattern(m_app.project().selectedPatternId);
        if (!p) return "err no pattern";
        QString out = QString("steps=%1").arg(p->stepCount);
        for (auto& d : p->channels) {
            QString st;
            for (size_t i = 0; i < d.steps.size(); ++i) st += d.steps[i].enabled ? 'x' : '.';
            out += QString(" | ch%1 steps=%2 notes=").arg(d.id).arg(st);
            for (auto& n : d.notes) out += QString("(%1@%2+%3)").arg(n.pitch).arg(n.start).arg(n.duration);
            QStringList vel;
            for (auto& n : d.notes) vel << QString::number(qRound(n.velocity * 100));
            if (!vel.isEmpty()) out += " vel=" + vel.join(',');
        }
        return out;
    }
    if (c == "leftsplit" && a.size() >= 2) {
        m_win.debugLeftDock(a[1].toInt());
        return "ok";
    }
    if (c == "leftsizes") return m_win.debugLeftSizes();
    if (c == "dock" && a.size() >= 2) {
        m_win.debugDock(a[1] == "top" ? Qt::TopDockWidgetArea : Qt::BottomDockWidgetArea);
        return "ok";
    }
    if (c == "layout") return m_win.debugLayout();
    if (c == "winsize" && a.size() >= 3) {
        m_win.resize(a[1].toInt(), a[2].toInt());
        return QString("ok %1x%2 min %3").arg(m_win.width()).arg(m_win.height()).arg(m_win.minimumSizeHint().width());
    }
    if (c == "split") {
        auto ids = m_app.splitPatternByChannel(m_app.project().selectedPatternId);
        QStringList l;
        for (auto& p : m_app.project().patterns) l << p.name;
        QStringList cl;
        for (auto& cc : m_app.project().clips)
            cl << QString("%1@t%2").arg(cc.name).arg(m_app.project().mixerIndex(0) * 0 + [&] {
                int i = 0;
                for (size_t k = 0; k < m_app.project().playlistTracks.size(); ++k)
                    if (m_app.project().playlistTracks[k].id == cc.trackId) i = (int)k + 1;
                return i;
            }());
        return QString("new=%1 patterns: %2 | clips: %3").arg(ids.size()).arg(l.join(", ")).arg(cl.join(", "));
    }
    if (c == "audioclip" && a.size() >= 2) {
        Id track = m_app.firstPlaylistTrack();
        Id id = m_app.addAudioClip(track, a[1], 0);
        return id ? "ok" : "err";
    }
    if (c == "clipfade" && a.size() >= 5) {
        auto& cl = m_app.project().clips;
        auto it = std::find_if(cl.begin(), cl.end(), [](const Clip& x) { return x.type == ClipType::Audio; });
        if (it == cl.end()) return "err no audio clip";
        Tick fi = a[1].toLongLong(), fo = a[2].toLongLong();
        float sh = a[3].toFloat(), g = a[4].toFloat();
        m_app.edit<Clip>(it->id, "test fade", [fi, fo, sh, g](Clip& x) {
            x.fadeIn = fi;
            x.fadeOut = fo;
            x.fadeInShape = sh;
            x.fadeOutShape = -sh;
            x.gain = g;
        });
        return "ok";
    }
    if (c == "pldrag" && a.size() >= 5) {   // left drag in the playlist: pldrag <track> <tick> <toTrack> <toTick> [xoffset of the press]
        auto* v = m_win.playlist()->view();
        QPoint p1 = v->debugPoint(a[1].toInt(), a[2].toLongLong()) + QPoint(a.size() > 5 ? a[5].toInt() : 0, 0),
               p2 = v->debugPoint(a[3].toInt(), a[4].toLongLong());
        sendDrag(v, p1, p2);
        return "ok";
    }
    if (c == "fit") {   // the playlist and piano roll zoomed to their content (web/scripts/showcase.py)
        m_win.playlist()->view()->zoomToFit();
        m_win.pianoRoll()->view()->zoomToFit();
        return "ok";
    }
    if (c == "plpinch" && a.size() >= 2) {   // trackpad pinch over the playlist: plpinch <value> -> "<ppt before> <ppt after>"
        auto* v = m_win.playlist()->view();
        double before = v->debugPpt();
        sendPinch(v, a[1].toDouble());
        return QString("%1 %2").arg(before).arg(v->debugPpt());
    }
    if (c == "patsteps" && a.size() >= 2) {   // set the selected pattern's step count
        auto* p = m_app.project().pattern(m_app.project().selectedPatternId);
        if (!p) return "err no pattern";
        int n = a[1].toInt();
        m_app.edit<Pattern>(p->id, "Pattern steps", [n](Pattern& pp) {
            pp.stepCount = n;
            for (auto& c : pp.channels)
                if ((int)c.steps.size() < n) c.steps.resize(n);
        });
        return "ok";
    }
    if (c == "browserplus" && a.size() >= 2) {   // search the browser and click the '+' on the first sample: "channels=<n>"
        auto* b = m_win.browser();
        b->debugSearch(a[1]);
        QPoint pt = b->debugAddButton();
        if (pt.x() < 0) return "err no sample";
        sendDrag(b->debugViewport(), pt, pt, 0);
        QString toast;
        for (auto* w : QApplication::topLevelWidgets())
            if (auto* l = w->findChild<QLabel*>(); l && w->isVisible() && (w->windowFlags() & Qt::ToolTip) == Qt::ToolTip)
                toast = l->text();
        return QString("channels=%1 toast=%2").arg(m_app.project().channels.size()).arg(toast);
    }
    if (c == "browserdirs") return m_win.browser()->debugLibrary();   // root library folders: "<name>:<rows>[:missing:<tooltip>] | ..."
    if (c == "browsermenu" && a.size() >= 3) {   // right-click a root library folder, pick an action: browsermenu <name> <action prefix>
        QString prefix = a.mid(2).join(' ');
        auto titles = std::make_shared<QString>();   // outlives this call when no menu opened
        QTimer::singleShot(0, [titles, prefix] {
            auto* m = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (!m) return;
            QAction* pick = nullptr;
            for (auto* act : m->actions()) {
                if (!act->text().isEmpty()) *titles += act->text() + ";";
                if (!pick && act->text().startsWith(prefix)) pick = act;
            }
            m->close();
            if (pick) pick->trigger();
        });
        if (!m_win.browser()->debugContext(a[1])) return "err no folder";
        return "menu=" + *titles;
    }
    if (c == "projpanel") return m_win.samplesPanel()->debugState();
    if (c == "projpick" &&
        a.size() >= 3) {   // click a row in the project panel: projpick <tab 0 samples / 1 patterns / 2 automation> <row>
        m_win.samplesPanel()->debugPick(a[1].toInt(), a[2].toInt());
        return m_win.samplesPanel()->debugState();
    }
    if (c == "patcombo") {   // pick the transport bar's "+ New pattern" entry: "selected=<name> patterns=<n>"
        const size_t before = m_app.project().patterns.size();
        for (auto* cb : m_win.findChildren<QComboBox*>())
            if (cb->toolTip().startsWith("Selected pattern")) cb->setCurrentIndex(cb->count() - 1);
        QElapsedTimer t;   // the pattern is added from a zero timer, which Qt 6.4 may not fire in one pass
        t.start();
        while (m_app.project().patterns.size() == before && t.elapsed() < 1000) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        const Pattern* p = m_app.project().pattern(m_app.project().selectedPatternId);
        return QString("selected=%1 patterns=%2").arg(p ? p->name : QString()).arg(m_app.project().patterns.size());
    }
    if (c == "samples" && a.size() >= 2) {   // project panel: samples drop <path> | samples open | samples show
        auto* sp = m_win.samplesPanel();
        if (a[1] == "drop" && a.size() >= 3)
            return sp->debugDropFile(a[2]) ? QString("sources=%1").arg(m_app.project().audioSources.size()) : "err";
        if (a[1] == "open") {
            sp->setTab(ProjectSamplesPanel::Samples);
            sp->debugDoubleClickFirst();
            int n = 0;
            for (auto* e : m_win.findChildren<AudioClipEditor*>())
                if (e->isVisible()) {
                    ++n;
                    if (a.size() >= 3) {   // samples open <png>: screenshot of the details window
                        QCoreApplication::processEvents();
                        e->grab().save(a[2]);
                    }
                }
            return QString("clipEditors=%1 clips=%2").arg(n).arg(m_app.project().clips.size());
        }
        if (a[1] == "remove" || a[1] == "unused") {
            sp->setTab(ProjectSamplesPanel::Samples);
            a[1] == "remove" ? sp->debugRemoveFirst() : sp->debugRemoveUnused();
            return QString("sources=%1 clips=%2").arg(m_app.project().audioSources.size()).arg(m_app.project().clips.size());
        }
        if (a[1] == "show") {
            sp->setTab(ProjectSamplesPanel::Samples);
            sp->debugShowFirst();
            return QString("selected=%1").arg(m_win.playlist()->view()->debugSelection().size());
        }
        return "err";
    }
    if (c == "editors") {   // visible plugin / instrument editor windows
        int n = 0;
        QString geo;   // "editors geo": where the last visible one sits, as its centre's offset from the screen's centre
        for (auto* pw : m_win.findChildren<PluginWindow*>())
            if (pw->isVisible()) {
                ++n;
                QPoint d = pw->geometry().center() - pw->screen()->availableGeometry().center();
                geo = QString("%1 %2").arg(d.x()).arg(d.y());
            }
        return a.value(1) == "geo" ? geo : QString::number(n);
    }
    if (c == "key" && a.size() >= 3) {   // a key press on a view: key pr|pl <QKeySequence text, e.g. Ctrl+A, Shift+I, PgUp, Del, 1>
        QWidget* v = a[1] == "pl" ? (QWidget*)m_win.playlist()->view() : (QWidget*)m_win.pianoRoll()->view();
        QKeyCombination k = QKeySequence(a[2])[0];
        v->setFocus();   // shortcut overrides go to the focused widget, as with a real key press
        QKeyEvent ev(QEvent::KeyPress, k.key(), k.keyboardModifiers());
        QCoreApplication::sendEvent(v, &ev);
        return "ok";
    }
    if (c == "plinfo") return m_win.playlist()->view()->debugInfo();
    if (c == "pltempo") {   // click "Tempo" in the playlist's header column (opens / closes the tempo lane): -> plinfo
        auto* v = m_win.playlist()->view();
        QPoint at = v->debugInfo().endsWith("tempo=0") ? QPoint(40, 12)
                                                       : QPoint(40, 34);   // closed: beside the ruler; open: heading the lane
        sendDrag(v, at, at, 0);
        return v->debugInfo();
    }
    if (c == "prlane" && a.size() >= 2) {   // piano-roll bottom lane: 0 velocity, 1 pan, 2 release, 3 fine pitch
        m_win.pianoRoll()->view()->setLane(a[1].toInt());
        return "ok";
    }
    if (c == "prrel") {   // release velocities (x100) of the first channel of the selected pattern, like patdata's vel=
        Pattern* p = m_app.project().pattern(m_app.project().selectedPatternId);
        if (!p || p->channels.empty()) return "err";
        QStringList v;
        for (auto& n : p->channels.front().notes) v << QString::number(qRound(n.releaseVelocity * 100));
        return v.join(',');
    }
    if (c == "plgain" && a.size() >= 2) {   // drag the first audio clip's gain handle up by <dy> px: "gain=<g>"
        auto& cl = m_app.project().clips;
        auto it = std::find_if(cl.begin(), cl.end(), [](const Clip& x) { return x.type == ClipType::Audio; });
        if (it == cl.end()) return "err no audio clip";
        Id id = it->id;
        auto* v = m_win.playlist()->view();
        QPoint p1 = v->debugGainHandle(id), p2 = p1 - QPoint(0, a[1].toInt());
        sendDrag(v, p1, p2);
        const Clip* after = m_app.project().clip(id);
        return after ? QString("gain=%1").arg(after->gain, 0, 'f', 2) : "err clip gone";
    }
    if (c == "plclipmenu" &&
        a.size() >= 2) {   // the first audio clip's menu button: plclipmenu <action prefix> [int typed into its prompt]
        auto& cl = m_app.project().clips;
        auto it = std::find_if(cl.begin(), cl.end(), [](const Clip& x) { return x.type == ClipType::Audio; });
        if (it == cl.end()) return "err no audio clip";
        Id id = it->id;
        QString prefix = a[1], titles;
        int value = a.value(2).toInt();
        QTimer::singleShot(0, [&titles, prefix, value] {
            auto* m = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (!m) return;
            QAction* pick = nullptr;
            for (auto* act : m->actions()) {
                if (!act->text().isEmpty()) titles += act->text().section('\t', 0, 0) + ";";
                if (!pick && act->text().startsWith(prefix)) pick = act;
            }
            QTimer::singleShot(0, [value] {
                if (auto* d = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
                    d->setIntValue(value);
                    d->accept();
                }
            });
            m->close();
            if (pick) pick->trigger();
        });
        auto* v = m_win.playlist()->view();
        QPoint at = v->debugMenuButton(id);
        sendDrag(v, at, at, 0);
        const Clip* after = m_app.project().clip(id);
        return QString("menu=%1 pitch=%2").arg(titles).arg(after ? after->pitch : -99);
    }
    if (c == "clipmode" && a.size() >= 2) {   // the open audio clip editor's Mode dropdown: click item <i> -> "mode=<n> open=<0|1>"
        AudioClipEditor* ed = nullptr;
        for (auto* e : m_win.findChildren<AudioClipEditor*>())
            if (e->isVisible()) ed = e;
        if (!ed) return "err no editor";
        QComboBox* cb = nullptr;
        for (auto* x : ed->findChildren<QComboBox*>())
            if (x->count() && x->itemText(0) == "Resample") cb = x;
        if (!cb) return "err no mode dropdown";
        cb->showPopup();
        QCoreApplication::processEvents();
        QAbstractItemView* view = cb->view();
        QPoint at = view->visualRect(view->model()->index(a[1].toInt(), 0)).center();
        sendDrag(view->viewport(), at, at, 0);
        QCoreApplication::processEvents();
        auto& cl = m_app.project().clips;
        auto it = std::find_if(cl.begin(), cl.end(), [](const Clip& x) { return x.type == ClipType::Audio; });
        return QString("mode=%1 open=%2").arg(it != cl.end() ? it->stretchMode : -1).arg(ed->isVisible());
    }
    if (c == "clips") {   // clips as track:start+length, then L = loops, A = audio; in project order
        QStringList out;
        auto& pr = m_app.project();
        for (auto& cl : pr.clips) {
            int ti = 0;
            while (ti < (int)pr.playlistTracks.size() && pr.playlistTracks[ti].id != cl.trackId) ++ti;
            out << QString("%1:%2+%3%4")
                       .arg(ti)
                       .arg(cl.start)
                       .arg(pr.clipLength(cl))
                       .arg(QString(cl.loopSource ? "L" : "") + (cl.type == ClipType::Audio ? "A" : ""));
        }
        return out.join(' ');
    }
    if (c == "clipeditor" && a.size() >= 2) {   // open the editor of the first audio clip and save a screenshot of it
        for (auto& cl : m_app.project().clips)
            if (cl.type == ClipType::Audio) {
                auto* e = new AudioClipEditor(m_app, cl.id, &m_win);
                e->show();
                QCoreApplication::processEvents();
                return e->grab().save(a[1]) ? "ok" : "err save";
            }
        return "err no audio clip";
    }
    if (c == "picker" &&
        a.size() >= 4) {   // open the effect / instrument picker: picker effect|instrument cards|list|pictures|-|star <png> [search words]
        ProcessorPicker dlg(m_app, a[1] == "instrument" ? ProcessorKind::Instrument : ProcessorKind::Effect, &m_win);
        if (a[2] == "cards" || a[2] == "list") dlg.findChild<QToolButton*>(a[2] == "list" ? "pickerList" : "pickerCards")->click();
        if (a[2] == "pictures") dlg.findChild<QToolButton*>("pickerPictures")->click();   // toggles the plugins' own pictures
        dlg.findChild<QLineEdit*>("pickerSearch")->setText(a.mid(4).join(' '));
        dlg.show();
        QCoreApplication::processEvents();
        auto* items = dlg.findChild<QListWidget*>("pickerItems");
        if (a[2] == "star" && items->currentItem()) {   // click the current card's star (cards view)
            QRect r = items->visualItemRect(items->currentItem());
            sendDrag(items->viewport(), QPoint(r.right() - 20, r.top() + 18), QPoint(r.right() - 20, r.top() + 18), 0);
            QCoreApplication::processEvents();
            QCoreApplication::processEvents();
        }
        QStringList sections, names;
        for (int r = 0; r < items->count(); ++r)
            (items->item(r)->flags() & Qt::ItemIsSelectable ? names : sections) << items->item(r)->text();
        if (!dlg.grab().save(a[3])) return "err save";
        return QString("view=%1 items=%2 current=%3 sections=%4 first=%5")
            .arg(dlg.cards() ? "cards" : "list")
            .arg(names.size())
            .arg(items->currentItem() ? items->currentItem()->text() : "-", sections.join(','), names.value(0));
    }
    if (c == "licensedialog" && a.size() >= 2) {   // the license dialog with a key typed in: licensedialog <png> [key] -> its status line
        std::unique_ptr<QDialog> d(license::makeDialog(&m_win, true));
        d->findChild<QPlainTextEdit*>("licenseKey")->setPlainText(a.mid(2).join(' '));
        d->show();
        QCoreApplication::processEvents();
        if (!d->grab().save(a[1])) return "err save";
        return d->findChild<QLabel*>("licenseStatus")->text();
    }
    if (c == "quit") {
        QTimer::singleShot(0, qApp, [] { qApp->quit(); });
        return "ok";
    }
    return "err unknown command (ping play stop note select channels stats screenshot editor action theme quit)";
}

}   // namespace mt
