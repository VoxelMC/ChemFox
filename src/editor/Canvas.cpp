#include "editor/Canvas.h"

#include "core/commands/Edits.h"
#include "core/model/Geometry.h"
#include "core/model/Labels.h"
#include "core/model/Mapping.h"
#include "editor/Templates.h"
#include "io/Export.h"
#include "io/Native.h"
#include "render/Layout.h"

#include <QApplication>
#include <QCheckBox>
#include <QColorDialog>
#include <QMenu>
#include <QClipboard>
#include <QComboBox>
#include <QCompleter>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QResizeEvent>
#include <QLabel>
#include <QMimeData>
#include <QNativeGestureEvent>
#include <QPointingDevice>
#include <QPainter>
#include <QPlainTextEdit>
#include <QVBoxLayout>
#include <algorithm>

namespace cd {

using namespace geom;

Canvas::Canvas(QWidget* parent) : QWidget(parent), renderer_(style_) {
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMinimumSize(400, 300);
    keymap_.load();
    undo_.setUndoLimit(500);  // each step holds a document snapshot
    globalSilenced_ = warnings::globalSilenced();
    recompute();
}

// ---------------------------------------------------------------------------
// Document state

void Canvas::setDocument(const Document& d) {
    undo_.clear();
    doc_ = d;
    selected_.clear();
    stickyAtom_.clear();
    if (doc_.needsLayout) {
        // Generated coordinates (e.g. SMILES-only files): arrange arrows and structures.
        doc_.needsLayout = false;
        recompute();
        if (!doc_.arrows.empty()) {
            if (doc_.schemes.empty()) edits::buildScheme(doc_);
            else edits::renumber(doc_);
            layout::layoutSchemes(doc_, renderer_, overlay_, nullptr, orthogonalArrange_);
        }
    }
    documentReplaced();
    zoomToFit();
}

void Canvas::resizeEvent(QResizeEvent* e) {
    QWidget::resizeEvent(e);
    if (fitPending_) zoomToFit();
}

void Canvas::edit(const QString& text, const std::function<void(Document&)>& fn, int mergeKey) {
    fitPending_ = false;
    Document after = doc_;
    fn(after);
    chem::capLonePairs(after);  // an edit can take lone pairs away (O to C, a new bond, a charge)
    // Keep compound numbers in scheme order as things change.
    bool autoNumbers = !after.schemes.empty() &&
                       std::any_of(after.molecules.begin(), after.molecules.end(),
                                   [](const Molecule& m) { return !m.number.isEmpty() && !m.numberManual; });
    if (autoNumbers) edits::renumber(after);
    undo_.push(new SnapshotCommand(this, text, doc_, after, mergeKey));
}

void Canvas::documentReplaced() {
    // Undo/redo or the reaction builder replaced the document mid-drag: the drag's ids
    // may be gone, so drop it rather than act on stale objects.
    if (drag_ != Drag::None) {
        drag_ = Drag::None;
        preview_.clear();
        rubber_ = {};
        unsetCursor();
    }
    // Drop selected ids that no longer exist.
    QSet<QString> live;
    for (const auto& m : doc_.molecules) {
        live.insert(m.id);
        for (const auto& a : m.atoms) live.insert(a.id);
        for (const auto& b : m.bonds) live.insert(b.id);
    }
    for (const auto& a : doc_.arrows) live.insert(a.id);
    for (const auto& t : doc_.texts) live.insert(t.id);
    for (const auto& c : doc_.curved) live.insert(c.id);
    for (const auto& b : doc_.brackets) live.insert(b.id);
    selected_.intersect(live);
    rotateIds_.intersect(live);
    if (curvedPending_ && !doc_.resolve(curvedFrom_, nullptr)) curvedPending_ = false;
    recompute();
    if (drag_ == Drag::None) updateHover(lastMouse_);
    update();
    emit documentChanged();
    emit infoTargetChanged();
}

QString Canvas::moleculeKey(const Molecule& m) const {
    QString k;
    k.reserve(int(m.atoms.size()) * 24);
    for (const auto& a : m.atoms)
        k += QString("%1|%2|%3|%4|%5|%6|%7|%8|%9;").arg(a.id, a.el).arg(a.x, 0, 'f', 3).arg(a.y, 0, 'f', 3)
                 .arg(a.charge).arg(a.radical).arg(a.label).arg(a.isotope).arg(a.hCount);
    for (const auto& b : m.bonds)
        k += QString("%1-%2:%3:%4:%5;").arg(b.a, b.b).arg(b.order).arg(int(b.stereo)).arg(int(b.line));
    return k;
}

void Canvas::resolveStyle() {
    QString prevName = style_.name;
    styleIssues_.clear();
    style_ = doc_.styleText.isEmpty() ? styles::resolveNamed(doc_.styleName, &styleIssues_)
                                      : styles::resolve(doc_.styleText, &styleIssues_);
    // Keep the zoom showing the same on-screen size when the bond length changes.
    double oldBl = renderer_.style().bondLength;
    renderer_ = Renderer(style_);
    if (oldBl > 0 && std::abs(oldBl - style_.bondLength) > 1e-6) zoom_ *= oldBl / style_.bondLength;
    if (prevName != style_.name) emit styleChanged();
}

void Canvas::recompute() {
    // A changed group table changes what labelled atoms mean: drop chemistry computed with the old one.
    if (groupsGen_ != labels::groupsGeneration()) {
        analysisCache_.clear();
        infoCache_.clear();
        groupsGen_ = labels::groupsGeneration();
    }
    resolveStyle();
    overlay_ = ChemOverlay{};
    analyses_.clear();
    if (analysisCache_.size() > 2000) analysisCache_.clear();
    for (const auto& m : doc_.molecules) {
        QString key = moleculeKey(m);
        auto it = analysisCache_.find(key);
        if (it == analysisCache_.end()) it = analysisCache_.insert(key, chem::analyze(m));
        analyses_[m.id] = *it;
        for (auto h = it->implicitH.begin(); h != it->implicitH.end(); ++h) overlay_.implicitH[h.key()] = h.value();
        overlay_.aromaticRings[m.id] = it->aromaticRings;
        for (auto c = it->cip.begin(); c != it->cip.end(); ++c) overlay_.cip[c.key()] = c.value();
    }
    refreshWarnings();
}

void Canvas::refreshWarnings() {
    all_ = warnings::check(doc_, analyses_, styleIssues_);
    active_ = warnings::active(all_, doc_, globalSilenced_);
    emit warningsChanged();
}

chem::MolInfo Canvas::info(const Molecule& m) {
    QString key = moleculeKey(m);
    auto it = infoCache_.find(key);
    if (it != infoCache_.end()) return *it;
    if (infoCache_.size() > 500) infoCache_.clear();
    return *infoCache_.insert(key, chem::info(m));
}

const Molecule* Canvas::infoMolecule() const {
    Hit h = hover();
    if (!h.molId.isEmpty()) return doc_.molecule(h.molId);
    for (const auto& m : doc_.molecules) {
        if (selected_.contains(m.id)) return &m;
        for (const auto& a : m.atoms) if (selected_.contains(a.id)) return &m;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Hit testing and hover

std::vector<Hit> Canvas::hitTest(QPointF screen) const {
    std::vector<Hit> hits;
    const QPointF pt = toPt(screen);
    const QPointF mp = renderer_.toModel(pt);
    const double px = 1.0 / (zoom_ * style_.bondLength);  // one screen pixel in bond units
    const double atomR = std::max(0.3, 7 * px), bondR = std::max(0.18, 5 * px);
    for (const auto& m : doc_.molecules) {
        for (const auto& a : m.atoms) {
            double d = len(a.pos() - mp);
            AtomLabel L = renderer_.atomLabel(m, a, overlay_);
            if (d < atomR) hits.push_back({Hit::AtomHit, a.id, m.id, d});
            else if (L.visible && L.bounds.contains(pt)) hits.push_back({Hit::AtomHit, a.id, m.id, atomR * 0.9});
        }
        for (const auto& b : m.bonds) {
            double d = distToSegment(mp, m.atom(b.a)->pos(), m.atom(b.b)->pos());
            if (d < bondR) hits.push_back({Hit::BondHit, b.id, m.id, d + 0.05});
        }
        QRectF nr = renderer_.numberRect(m, overlay_);
        if (!nr.isNull() && nr.adjusted(-2, -2, 2, 2).contains(pt)) hits.push_back({Hit::NumberHit, m.id, m.id, 0.15});
    }
    for (const auto& a : doc_.arrows) {
        ArrowGeom g = renderer_.arrowGeom(a, &doc_);
        double d = 1e9;
        for (size_t i = 0; i + 1 < g.path.size(); ++i) d = std::min(d, distToSegment(pt, g.path[i], g.path[i + 1]));
        d /= style_.bondLength;
        if (d < std::max(0.25, 6 * px)) hits.push_back({Hit::ArrowHit, a.id, {}, d + 0.02});
        else if (g.textRect.contains(pt)) hits.push_back({Hit::ArrowHit, a.id, {}, 0.2});
    }
    for (const auto& t : doc_.texts)
        if (renderer_.textRect(t).adjusted(-2, -2, 2, 2).contains(pt)) hits.push_back({Hit::TextHit, t.id, {}, 0.1});
    for (const auto& b : doc_.brackets) {
        const BracketGeom g = renderer_.bracketGeom(b);
        const double tol = std::max(4.0, 6 / zoom_);
        double dd = std::min(distToSegment(pt, g.leftBar.p1(), g.leftBar.p2()),
                             distToSegment(pt, g.rightBar.p1(), g.rightBar.p2()));
        // The arms count too, so a wide pair can be grabbed along its top and bottom.
        for (const QPainterPath* path : {&g.left, &g.right})
            for (int i = 0; i + 1 < path->elementCount(); ++i) {
                const QPainterPath::Element e0 = path->elementAt(i), e1 = path->elementAt(i + 1);
                if (e1.type == QPainterPath::LineToElement)
                    dd = std::min(dd, distToSegment(pt, QPointF(e0.x, e0.y), QPointF(e1.x, e1.y)));
            }
        const bool onLabel = (!g.labelRect.isNull() && g.labelRect.adjusted(-2, -2, 2, 2).contains(pt)) ||
                             (!g.subRect.isNull() && g.subRect.adjusted(-2, -2, 2, 2).contains(pt));
        if (dd < tol || onLabel) hits.push_back({Hit::BracketHit, b.id, {}, (onLabel ? 0.1 : dd / style_.bondLength) + 0.04});
    }
    for (const auto& ps : renderer_.plusSigns(doc_, overlay_))
        if (ps.rect.adjusted(-2, -2, 2, 2).contains(pt)) hits.push_back({Hit::PlusHit, ps.id(), {}, 0.12});
    for (const auto& c : doc_.curved) {
        const CurvedGeom g = renderer_.curvedGeom(c, doc_, overlay_);
        if (!g.ok) continue;
        double d = 1e9;
        for (size_t i = 0; i + 1 < g.points.size(); ++i) d = std::min(d, distToSegment(pt, g.points[i], g.points[i + 1]));
        d /= style_.bondLength;
        if (d < std::max(0.2, 5 * px)) hits.push_back({Hit::CurvedHit, c.id, {}, d + 0.03});
    }
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.dist < b.dist; });
    return hits;
}

void Canvas::updateHover(QPointF screen) {
    QString before = hover().id + QString::number(hover().kind);
    auto hits = mouseInside_ ? hitTest(screen) : std::vector<Hit>{};
    if (!stickyAtom_.isEmpty()) {
        // A keyboard chain keeps its atom wherever the mouse goes, until Escape or a click.
        const Molecule* m = doc_.moleculeOfAtom(stickyAtom_);
        if (m && drag_ == Drag::None) hits = {Hit{Hit::AtomHit, stickyAtom_, m->id, 0}};
        else stickyAtom_.clear();
    }
    bool same = hits.size() == hits_.size();
    for (size_t i = 0; same && i < hits.size(); ++i) same = hits[i].id == hits_[i].id && hits[i].kind == hits_[i].kind;
    hits_ = hits;
    if (!same) hoverIndex_ = 0;
    QString after = hover().id + QString::number(hover().kind);
    if (before != after) {
        update();
        emit infoTargetChanged();
        updateStatus();
    }
}

QString Canvas::hoverTargetName(const Hit& h) const {
    switch (h.kind) {
    case Hit::AtomHit: return "atom";
    case Hit::BondHit: return "bond";
    case Hit::ArrowHit: return "arrow";
    case Hit::TextHit: return "text";
    case Hit::NumberHit: return "number";
    case Hit::CurvedHit: return "mechanism";
    case Hit::PlusHit: return "plus";
    case Hit::BracketHit: return "bracket";
    default: return {};
    }
}

// Hover hints use a small markup that the status bar draws as keycaps and boxes (see HintBar):
// "Title — keys: action · keys: action", where [k] is a key and {drag} a mouse action.
void Canvas::updateStatus() {
    Hit h = hover();
    if (mapMode_) {
        emit status("Mapping — {drag} reactant atom to product atom: map them · {drag} atom to empty space: unmap it · "
                    "[Esc] or [Ctrl]+[M]: done");
        return;
    }
    QString more = hits_.size() > 1 ? QString(" · [Tab]: next of %1 overlapping").arg(hits_.size()) : QString();
    switch (h.kind) {
    case Hit::AtomHit: {
        const Atom* a = doc_.molecule(h.molId)->atom(h.id);
        QString what = a->label.isEmpty() ? a->el : a->label;
        emit status(QString("Atom %1 — [C] [N] [O] [S] [P] [F] [H] [l] [b] [i]: element · [Enter]: label · [+] [−]: charge · "
                            "[RBracket] [LBracket]: hydrogens · [1] [2] [3]: grow bond · [Shift]+[3…8]: ring · [r]: benzene · "
                            "{drag}: new bond · [Ctrl]+[Alt]+{drag}: move it (or drag once selected)%2").arg(what, more));
        break;
    }
    case Hit::BondHit:
        emit status("Bond — [1] [2] [3]: order · [w] [h] [y]: wedge / hash / wavy · [d] [Shift]+[D]: dashed / resonance · "
                    "[f]: flip · [Shift]+[3…8]: fuse ring · [r]: benzene · {drag}: move molecule" + more);
        break;
    case Hit::ArrowHit:
        emit status("Arrow — [Enter]: conditions · [k]: arrow kind · {drag} an end: resize · {drag} corner or leg: reshape bent arrow · "
                    "[Ctrl]+{drag}: move · {right-click}: more" + more);
        break;
    case Hit::TextHit: emit status("Text — [Enter]: edit" + more); break;
    case Hit::BracketHit:
        emit status("Brackets — [Enter]: charge outside them · {drag} a corner: resize · {drag}: move · "
                    "{right-click}: shape, subscript and colour" + more);
        break;
    case Hit::PlusHit: emit status("Plus sign — [Delete]: remove it · {right-click}: more" + more); break;
    case Hit::CurvedHit:
        emit status("Mechanism arrow — {drag} curve or handles: shape it · {drag} an end onto an atom or bond: attach it · "
                    "[K]: electron pair / single electron · [F]: flip side · {right-click}: reset shape and more" + more);
        break;
    case Hit::NumberHit: emit status("Compound number — [Enter]: edit number or caption" + more); break;
    default: {
        static const char* drags[] = {"{drag}: select", "{drag}: draw a chain", "{drag}: draw an arrow",
                                      "{click}: add a corner · {double-click} or [Enter]: finish bent arrow",
                                      "{click}: add text", "{drag} from an atom or bond: where the electrons go"};
        emit status(QString("Empty canvas — %1 · [C] [N] [O] …: atom · [Shift]+[3…8]: ring · [r]: benzene · [a]: arrow · "
                            "[t]: text · {drag} from an atom: bond · [Ctrl]+{drag}: move · {wheel}: zoom · "
                            "{middle-drag} or [Space]+{drag}: pan")
                        .arg(drags[int(tool_)]));
    }
    }
}

// ---------------------------------------------------------------------------
// Painting

void Canvas::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.fillRect(rect(), style_.background);
    p.setRenderHint(QPainter::Antialiasing);

    // Optional dot grid (Preferences → Drawing, or right-click empty canvas). Hidden when the dots
    // would be closer than a few pixels.
    if (showGrid_) {
        const double step = gridSize_ * style_.bondLength * zoom_;  // screen pixels
        if (step >= 6) {
            QColor dot = style_.background.lightnessF() < 0.5 ? QColor(255, 255, 255, 70) : QColor(0, 0, 0, 70);
            p.save();
            p.setPen(QPen(dot, std::clamp(step / 12, 1.0, 2.0), Qt::SolidLine, Qt::RoundCap));
            const QPointF o = toScreen(QPointF(0, 0));
            const double x0 = std::fmod(o.x(), step) - step, y0 = std::fmod(o.y(), step) - step;
            QVector<QPointF> pts;
            for (double y = y0; y < height() + step; y += step)
                for (double x = x0; x < width() + step; x += step) pts << QPointF(x, y);
            p.drawPoints(pts.constData(), int(pts.size()));
            p.restore();
        }
    }

    // Optional page-width guide (View menu): the style's page width, from a fixed origin,
    // which is where Arrange Scheme wraps rows.
    if (showPageGuide_) {
        p.save();
        QColor guide = style_.background.lightnessF() < 0.5 ? QColor(255, 255, 255, 40) : QColor(0, 0, 0, 40);
        p.setPen(QPen(guide, 1, Qt::DashLine));
        double x0 = toScreen(QPointF(0, 0)).x(), x1 = toScreen(QPointF(style_.pageWidth, 0)).x();
        p.drawLine(QPointF(x0, 0), QPointF(x0, height()));
        p.drawLine(QPointF(x1, 0), QPointF(x1, height()));
        p.setPen(guide.darker(100));
        p.drawText(QPointF(x1 + 4, 14), QString("page width %1 pt").arg(style_.pageWidth, 0, 'f', 0));
        p.restore();
    }

    p.save();
    p.translate(pan_);
    p.scale(zoom_, zoom_);
    Decorations deco;
    Hit h = hover();
    if (drag_ == Drag::None || drag_ == Drag::BondFromAtom || drag_ == Drag::MapLink)
        deco.hoverId = h.kind == Hit::NumberHit ? "num:" + h.id : h.id;
    else if (drag_ == Drag::DrawCurved || drag_ == Drag::CurvedFrom || drag_ == Drag::CurvedTo)
        deco.hoverId = curvedTarget_.id;  // where the arrow end will attach
    deco.selected = selected_;
    deco.forceMaps = mapMode_;
    if (mapMode_ || doc_.showMaps) {
        // Show where the hovered (or dragged-from) atom is mapped to.
        QString atom = drag_ == Drag::MapLink ? pressHit_.id : (h.kind == Hit::AtomHit ? h.id : QString());
        if (!atom.isEmpty())
            if (Step* st = mapping::stepOfAtom(doc_, atom))
                for (const auto& id : mapping::partners(doc_, *st, atom)) deco.linked.insert(id);
    }
    for (const auto& w : active_) deco.warned.insert(w.target());
    deco.editingId = editingId_;
    const Molecule* stickyMol = stickyAtom_.isEmpty() ? nullptr : doc_.moleculeOfAtom(stickyAtom_);
    if (stickyMol) deco.hoverId.clear();  // the orange mark below says where keys go
    renderer_.draw(p, doc_, overlay_, &deco);

    // The atom a keyboard chain is growing from: light orange.
    if (stickyMol) {
        QPointF c = renderer_.toPt(stickyMol->atom(stickyAtom_)->pos());
        double r = style_.bondLength * 0.3;
        p.setPen(QPen(QColor(245, 150, 50), style_.lineWidth * 0.8));
        p.setBrush(QColor(255, 180, 100, 90));
        p.drawEllipse(c, r, r);
    }

    // Warning markers on arrows.
    for (const auto& w : active_) {
        if (const Arrow* a = doc_.arrow(w.objectId)) {
            ArrowGeom g = renderer_.arrowGeom(*a, &doc_);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(232, 152, 0));
            p.drawEllipse(g.head + QPointF(4, -6), style_.bondLength * 0.09, style_.bondLength * 0.09);
        }
    }

    // A mechanism arrow waiting for its second key: a dashed line from where it starts to the mouse.
    if (curvedPending_ && mouseInside_ && drag_ == Drag::None) {
        QPointF s;
        if (doc_.resolve(curvedFrom_, &s)) {
            QPen pen(QColor(230, 140, 20), style_.lineWidth, Qt::DashLine, Qt::RoundCap);
            pen.setCosmetic(false);
            p.setPen(pen);
            p.drawLine(renderer_.toPt(s), toPt(lastMouse_));
        }
    }
    // Snap guides while Shift+dragging.
    if (!guides_.empty()) {
        QPen gp(QColor(230, 60, 160), 1);
        gp.setCosmetic(true);
        p.setPen(gp);
        for (const auto& g : guides_) p.drawLine(g);
    }
    // Corner handles on the brackets under the mouse or selected: drag one to resize them.
    if (drag_ != Drag::Rotate)
        for (const auto& b : doc_.brackets) {
            if (b.id != hover().id && !selected_.contains(b.id)) continue;
            QPen hp(QColor(66, 133, 244), 1.2);
            hp.setCosmetic(true);
            p.setPen(hp);
            p.setBrush(Qt::white);
            const QRectF box = renderer_.bracketGeom(b).box;
            const double k = 3.5 / zoom_;
            for (QPointF q : {box.topLeft(), box.topRight(), box.bottomRight(), box.bottomLeft()})
                p.drawRect(QRectF(q - QPointF(k, k), QSizeF(2 * k, 2 * k)));
        }

    // Rotation handle: a line up from the centre to a round grip.
    if (!rotateIds_.isEmpty()) {
        QPointF hp = renderer_.toPt(rotateHandle()), cp = renderer_.toPt(rotateCenter_);
        if (drag_ != Drag::Rotate) {
            QRectF b;
            for (const auto& id : rotateIds_) b |= objectRect(id);
            cp = b.center();
        }
        QPen rp(QColor(66, 133, 244), 1.2);
        rp.setCosmetic(true);
        p.setPen(rp);
        p.setBrush(Qt::NoBrush);
        p.drawLine(cp, hp);
        const double k = 4 / zoom_;
        p.drawLine(cp - QPointF(k, 0), cp + QPointF(k, 0));
        p.drawLine(cp - QPointF(0, k), cp + QPointF(0, k));
        p.setBrush(Qt::white);
        p.drawEllipse(hp, 6 / zoom_, 6 / zoom_);
    }

    if (preview_.size() >= 2) {
        QPen pen(QColor(66, 133, 244), style_.lineWidth * 1.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        if (drag_ == Drag::MapLink) {
            pen.setColor(QColor(230, 140, 20));
            pen.setDashPattern({3, 2});
        }
        p.setPen(pen);
        QPolygonF poly;
        for (auto& q : preview_) poly << renderer_.toPt(q);
        p.drawPolyline(poly);
        p.setBrush(QColor(66, 133, 244));
        p.setPen(Qt::NoPen);
        for (auto& q : poly) p.drawEllipse(q, style_.lineWidth * 1.5, style_.lineWidth * 1.5);
    }
    p.restore();

    if (drag_ == Drag::Rubber && !rubber_.isNull()) {
        p.setPen(QPen(QColor(66, 133, 244), 1, Qt::DashLine));
        p.setBrush(QColor(66, 133, 244, 30));
        p.drawRect(rubber_);
    }
    if (doc_.empty()) {
        p.setPen(style_.background.lightnessF() < 0.5 ? QColor(160, 160, 160) : QColor(140, 140, 140));
        QFont f = font();
        f.setPointSizeF(11);
        p.setFont(f);
        p.drawText(rect(), Qt::AlignCenter,
                   "Hover and type: C N O … for atoms, Shift+6 for a ring, r for benzene.\n"
                   "Pick Chain on the toolbar to draw chains, or paste a SMILES or InChI with Ctrl+V.");
    }
}

// ---------------------------------------------------------------------------
// Mouse

QSet<QString> Canvas::moveSetFor(const Hit& h) {
    QString obj = h.molId.isEmpty() ? h.id : h.molId;
    if (selected_.contains(obj)) return selected_;
    return {obj};
}

void Canvas::mousePressEvent(QMouseEvent* e) {
    setFocus();
    lastMouse_ = e->position();
    mouseInside_ = true;
    stickyAtom_.clear();
    updateHover(e->position());
    pressScreen_ = e->position();
    pressModel_ = toModel(e->position());
    lastDragModel_ = pressModel_;
    dragMoved_ = false;
    preview_.clear();
    Hit h = hover();
    pressHit_ = h;
    const auto mods = e->modifiers();

    if (e->button() == Qt::MiddleButton || e->button() == Qt::RightButton ||
        (e->button() == Qt::LeftButton && spaceDown_)) {
        drag_ = Drag::Pan;
        setCursor(Qt::ClosedHandCursor);
        return;
    }
    if (e->button() != Qt::LeftButton) return;

    auto startMove = [&](QSet<QString> set) {
        drag_ = Drag::Move;
        dragOrig_ = doc_;
        moveBase_ = doc_;
        altDuplicate_ = false;
        dupMade_ = false;
        atomMove_ = false;
        guides_.clear();
        moveSet_ = std::move(set);
        // What snaps to the grid: the atom or bond end under the mouse, an arrow's tail, a text's corner.
        moveRef_ = pressModel_;
        if (h.kind == Hit::AtomHit) {
            if (const Molecule* m = doc_.moleculeOfAtom(h.id)) moveRef_ = m->atom(h.id)->pos();
        } else if (h.kind == Hit::BondHit) {
            if (const Molecule* m = doc_.molecule(h.molId))
                if (const Bond* b = m->bond(h.id)) moveRef_ = m->atom(b->a)->pos();
        } else if (h.kind == Hit::ArrowHit) {
            if (const Arrow* a = doc_.arrow(h.id)) moveRef_ = a->tail();
        } else if (h.kind == Hit::TextHit) {
            for (const auto& t : doc_.texts) if (t.id == h.id) moveRef_ = QPointF(t.x, t.y);
        } else if (h.kind == Hit::BracketHit) {
            if (const Bracket* b = doc_.bracket(h.id)) moveRef_ = b->rect().topLeft();
        }
    };
    if (mapMode_) {
        // Mapping mode only links atoms; everything else stays put.
        drag_ = h.kind == Hit::AtomHit ? Drag::MapLink : Drag::None;
        return;
    }
    // The rotation handle, while it is shown; a press anywhere else puts it away.
    if (!rotateIds_.isEmpty()) {
        if (len(modelToScreen(rotateHandle()) - e->position()) < 10) {
            QRectF b;
            for (const auto& id : rotateIds_) b |= objectRect(id);
            rotateCenter_ = renderer_.toModel(b.center());
            rotateReach_ = b.height() / 2;
            const QPointF v = rotateHandle() - rotateCenter_;
            rotateStart_ = std::atan2(v.y(), v.x());
            rotateShown_ = 0;
            dragOrig_ = doc_;
            drag_ = Drag::Rotate;
            return;
        }
        rotateIds_.clear();
        update();
    }
    // Arrow tools draw wherever you press, even over structures.
    if (tool_ == Tool::Arrow) { drag_ = Drag::DrawArrow; return; }
    if (tool_ == Tool::Mechanism && !(mods & Qt::ControlModifier)) { drag_ = Drag::DrawCurved; return; }
    if (tool_ == Tool::BentArrow) {
        bentPts_.push_back(bentSnap(pressModel_, !(mods & Qt::AltModifier)));
        drag_ = Drag::None;
        update();
        return;
    }
    if (tool_ == Tool::Text && h.kind != Hit::TextHit && h.kind != Hit::ArrowHit) {
        drag_ = Drag::None;
        addTextAt(pressModel_);
        return;
    }
    // The handles of a hovered or selected mechanism arrow: its ends (drag to move or re-attach) and its two
    // control points (drag to shape the curve).
    if (!(mods & Qt::ControlModifier)) {
        QString cid;
        const int which = curvedHandleAt(e->position(), &cid);
        if (which >= 0) {
            pressHit_ = {Hit::CurvedHit, cid, {}, 0};
            dragOrig_ = doc_;
            static const Drag kinds[] = {Drag::CurvedFrom, Drag::CurvedTo, Drag::CurvedC1, Drag::CurvedC2};
            drag_ = kinds[which];
            return;
        }
    }
    // A corner of the brackets under the mouse (or selected): drag it to resize them.
    if (!(mods & Qt::ControlModifier)) {
        QString bid;
        const int corner = bracketCornerAt(e->position(), &bid);
        if (corner >= 0) {
            pressHit_ = {Hit::BracketHit, bid, {}, 0};
            dragOrig_ = doc_;
            dragIndex_ = corner;
            drag_ = Drag::BracketCorner;
            return;
        }
    }
    // Arrow ends win over anything else close by (an arrow usually points right at an atom).
    if (!(mods & Qt::ControlModifier)) {
        QString arrowId;
        bool head = false;
        if (arrowEndAt(e->position(), &arrowId, &head)) {
            pressHit_ = {Hit::ArrowHit, arrowId, {}, 0};
            dragOrig_ = doc_;
            drag_ = head ? Drag::ArrowHead : Drag::ArrowTail;
            return;
        }
    }
    // Atoms move on their own: drag a selected atom (Alt+click selects one, a selection box several) to move
    // the selected atoms, or Ctrl+Alt+drag any atom. A plain drag from an atom still draws a bond.
    if (h.kind == Hit::AtomHit) {
        const bool ctrlAlt = (mods & Qt::ControlModifier) && (mods & Qt::AltModifier);
        if (ctrlAlt || (selected_.contains(h.id) && !(mods & (Qt::ControlModifier | Qt::AltModifier)))) {
            startMove(selected_.contains(h.id) ? selected_ : QSet<QString>{h.id});
            atomMove_ = true;
            return;
        }
    }
    if ((mods & Qt::ControlModifier) && h.kind != Hit::None) { startMove(moveSetFor(h)); return; }
    // Alt+drag (Option on macOS) moves a copy and leaves the original. On an atom only when its structure
    // is selected: otherwise Alt+drag from an atom draws a bond at any angle.
    if (mods & Qt::AltModifier) {
        const bool dup = h.kind == Hit::BondHit || h.kind == Hit::ArrowHit || h.kind == Hit::TextHit ||
                         h.kind == Hit::CurvedHit || h.kind == Hit::BracketHit ||
                         (h.kind == Hit::AtomHit && selected_.contains(h.molId));
        if (dup) { startMove(moveSetFor(h)); altDuplicate_ = true; return; }
    }
    if ((mods & Qt::ShiftModifier) && h.kind == Hit::None) { drag_ = Drag::Rubber; rubber_ = {}; return; }

    switch (h.kind) {
    case Hit::AtomHit: drag_ = Drag::BondFromAtom; break;
    case Hit::BondHit: startMove(moveSetFor(h)); break;
    case Hit::ArrowHit: {
        ArrowGeom g = renderer_.arrowGeom(*doc_.arrow(h.id), &doc_);
        QPointF pt = toPt(e->position());
        double tol = std::max(style_.arrowHeadLength, 8 / zoom_);
        dragOrig_ = doc_;
        if (len(pt - g.head) < tol) { drag_ = Drag::ArrowHead; break; }
        if (len(pt - g.tail) < tol) { drag_ = Drag::ArrowTail; break; }
        if (g.path.size() > 2) {
            // Bent arrows reshape: grab a corner, or a segment to slide it sideways.
            // (Ctrl+drag, or Move in the right-click menu, moves the whole arrow.)
            for (size_t i = 1; i + 1 < g.path.size(); ++i)
                if (len(pt - g.path[i]) < tol) { drag_ = Drag::ArrowCorner; dragIndex_ = int(i); break; }
            if (drag_ == Drag::ArrowCorner) break;
            double best = 1e9;
            for (size_t i = 0; i + 1 < g.path.size(); ++i) {
                double dd = distToSegment(pt, g.path[i], g.path[i + 1]);
                if (dd < best) { best = dd; dragIndex_ = int(i); }
            }
            if (best < tol) { drag_ = Drag::ArrowSegment; break; }
        }
        startMove(moveSetFor(h));
        break;
    }
    case Hit::TextHit:
    case Hit::BracketHit: startMove(moveSetFor(h)); break;
    case Hit::CurvedHit: dragOrig_ = doc_; drag_ = Drag::CurvedBulge; break;  // drag the curve to reshape it
    case Hit::NumberHit: drag_ = Drag::None; break;
    default:
        // Empty canvas: marquee select, or a chain with the Chain tool.
        drag_ = tool_ == Tool::Chain ? Drag::Chain : Drag::Rubber;
        rubber_ = {};
        break;
    }
}

void Canvas::mouseMoveEvent(QMouseEvent* e) {
    QPointF pos = e->position();
    QPointF prev = lastMouse_;
    lastMouse_ = pos;
    mouseInside_ = true;
    if (drag_ == Drag::None) {
        if (tool_ == Tool::BentArrow && !bentPts_.empty()) {
            preview_ = bentPts_;
            preview_.push_back(bentSnap(toModel(pos), !(e->modifiers() & Qt::AltModifier)));
            update();
        }
        updateHover(pos);
        // A move cursor over arrow ends says "grab me" (not while drawing arrows or mapping).
        if (!mapMode_ && !spaceDown_ && tool_ != Tool::Arrow && tool_ != Tool::BentArrow) {
            QString id;
            bool head = false;
            if (arrowEndAt(pos, &id, &head)) setCursor(Qt::SizeAllCursor);
            else if (tool_ == Tool::Select) unsetCursor();
            else setCursor(tool_ == Tool::Text ? Qt::IBeamCursor : Qt::CrossCursor);
        }
        return;
    }
    if (!dragMoved_ && (pos - pressScreen_).manhattanLength() > 4) dragMoved_ = true;
    const bool snap = !(e->modifiers() & Qt::AltModifier);
    const QPointF mp = toModel(pos);

    switch (drag_) {
    case Drag::Pan:
        fitPending_ = false;
        pan_ += pos - prev;
        break;
    case Drag::BondFromAtom: {
        if (!dragMoved_) break;
        const Molecule* m = doc_.molecule(pressHit_.molId);
        QPointF start = m->atom(pressHit_.id)->pos();
        auto hits = hitTest(pos);
        auto target = std::find_if(hits.begin(), hits.end(),
                                   [&](const Hit& x) { return x.kind == Hit::AtomHit && x.id != pressHit_.id; });
        if (target != hits.end()) {
            preview_ = {start, doc_.moleculeOfAtom(target->id)->atom(target->id)->pos()};
        } else if (len(mp - start) > 1.6) {
            preview_ = edits::chainPoints(doc_, pressHit_.id, start, mp, snap);
        } else {
            QPointF v = mp - start;
            double ang = std::atan2(v.y(), v.x());
            preview_ = {start, snap ? start + QPointF(std::cos(snapAngle(ang)), std::sin(snapAngle(ang))) : mp};
        }
        break;
    }
    case Drag::Chain:
        if (dragMoved_) preview_ = edits::chainPoints(doc_, std::nullopt, pressModel_, mp, snap);
        break;
    case Drag::DrawArrow: {
        if (!dragMoved_) break;
        QPointF v = mp - pressModel_;
        if (snap) {
            double ang = snapAngle(std::atan2(v.y(), v.x()), M_PI / 12);
            v = QPointF(std::cos(ang), std::sin(ang)) * len(v);
        }
        preview_ = {pressModel_, pressModel_ + v};
        break;
    }
    case Drag::BracketCorner: {
        const Bracket* orig = dragOrig_.bracket(pressHit_.id);
        Bracket* b = doc_.bracket(pressHit_.id);
        if (!orig || !b) break;
        const QPointF q = (snapGrid_ && snap) ? snapToGrid(mp) : mp;
        QRectF r = orig->rect();
        const bool left = dragIndex_ == 0 || dragIndex_ == 3, top = dragIndex_ <= 1;
        // The dragged corner follows the mouse; the opposite one stays put.
        b->setRect(QRectF(QPointF(left ? q.x() : r.left(), top ? q.y() : r.top()),
                          QPointF(left ? r.right() : q.x(), top ? r.bottom() : q.y()))
                       .normalized());
        break;
    }
    case Drag::MapLink: {
        if (!dragMoved_) break;
        QPointF start = doc_.molecule(pressHit_.molId)->atom(pressHit_.id)->pos();
        auto hits = hitTest(pos);
        auto target = std::find_if(hits.begin(), hits.end(),
                                   [&](const Hit& x) { return x.kind == Hit::AtomHit && x.id != pressHit_.id; });
        preview_ = {start, target != hits.end() ? doc_.molecule(target->molId)->atom(target->id)->pos() : mp};
        updateHover(pos);
        break;
    }
    case Drag::Move: {
        if (!dragMoved_) break;
        if (altDuplicate_ && !dupMade_) {
            // The first movement of an Alt+drag makes the copies; from here on they are what moves.
            dupMade_ = true;
            QSet<QString> objs;
            for (const auto& id : moveSet_) {
                if (const Molecule* m = dragOrig_.moleculeOfAtom(id)) objs.insert(m->id);
                else if (const Molecule* m = dragOrig_.moleculeOfBond(id)) objs.insert(m->id);
                else objs.insert(id);
            }
            moveBase_ = dragOrig_;
            moveSet_ = edits::duplicate(moveBase_, objs, QPointF(0, 0));
        }
        // Always from the starting positions, so grid and guide snapping land exactly.
        QPointF delta = mp - pressModel_;
        if (snapGrid_) delta = snapToGrid(moveRef_ + delta) - moveRef_;
        doc_ = moveBase_;
        guides_.clear();
        if (e->modifiers() & Qt::ShiftModifier) delta += snapGuideDelta(moveSet_, delta);
        edits::moveObjects(doc_, moveSet_, delta);
        lastDragModel_ = mp;
        break;
    }
    case Drag::DrawCurved: {
        if (!dragMoved_ || (pressHit_.kind != Hit::AtomHit && pressHit_.kind != Hit::BondHit)) break;
        QPointF s, end;
        curvedTarget_ = curvedTargetAt(pos, mp, &end);
        if (doc_.resolve(endFor(pressHit_, pressModel_), &s)) preview_ = {s, end};
        break;
    }
    case Drag::CurvedFrom:
    case Drag::CurvedTo: {
        if (!dragMoved_) break;
        // The end follows the mouse, locking onto the nearest atom or bond (highlighted) at exactly the spot it's
        // over: that offset is kept, so it moves with the structure. Out in the open it's a free end.
        doc_ = dragOrig_;
        CurvedArrow* c = doc_.curvedArrow(pressHit_.id);
        if (!c) break;
        const bool tip = drag_ == Drag::CurvedTo;
        curvedTarget_ = curvedTargetAt(pos, mp, nullptr);
        CurvedEnd ne = endFor(curvedTarget_, mp);
        const CurvedEnd& other = tip ? c->from : c->to;
        if (ne.attached() && ne.atom == other.atom && ne.bond == other.bond) {  // not onto its own other end
            curvedTarget_ = {};
            ne = endFor(Hit{}, mp);
        }
        ne.lonePair = false;  // placed by hand: it sits where it was put
        QPointF anchor;
        doc_.resolve(ne, &anchor);
        const QPointF offset = ne.attached() ? mp - anchor : QPointF(0, 0);
        *c = withShape(*c, doc_);
        if (tip) { c->to = ne; c->toOff = offset; }
        else { c->from = ne; c->fromOff = offset; }
        preview_.clear();
        break;
    }
    case Drag::CurvedBulge: {
        if (!dragMoved_) break;
        doc_ = dragOrig_;
        CurvedArrow* c = doc_.curvedArrow(pressHit_.id);
        if (!c) break;
        // Dragging the curve bends it: both control points move so its middle follows the mouse (a cubic's
        // middle moves three quarters as far as its control points).
        *c = withShape(*c, doc_);
        const QPointF delta = (mp - pressModel_) / 0.75;
        c->c1 += delta;
        c->c2 += delta;
        break;
    }
    case Drag::CurvedC1:
    case Drag::CurvedC2: {
        if (!dragMoved_) break;
        doc_ = dragOrig_;
        CurvedArrow* c = doc_.curvedArrow(pressHit_.id);
        if (!c) break;
        *c = withShape(*c, doc_);
        (drag_ == Drag::CurvedC1 ? c->c1 : c->c2) += mp - pressModel_;
        break;
    }
    case Drag::Rotate: {
        if (!dragMoved_) break;
        const QPointF v = mp - rotateCenter_;
        double ang = std::atan2(v.y(), v.x()) - rotateStart_;
        if (snap) ang = snapAngle(ang, M_PI / 12);  // 15° steps; Alt turns freely
        rotateShown_ = ang;
        doc_ = dragOrig_;
        edits::transformAbout(doc_, rotateIds_, rotateCenter_, std::cos(ang), -std::sin(ang), std::sin(ang), std::cos(ang));
        emit status(QString("Rotate %1° — 15° steps · hold [Alt]: turn freely").arg(std::round(ang * 180 / M_PI)));
        break;
    }
    case Drag::ArrowHead:
    case Drag::ArrowTail: {
        if (!dragMoved_) break;
        doc_ = dragOrig_;
        Arrow* a = doc_.arrow(pressHit_.id);
        // The end pivots around its neighbouring point (the last corner, for a bent arrow).
        auto path = a->path();
        QPointF fixed = drag_ == Drag::ArrowHead ? path[path.size() - 2] : path[1];
        QPointF v = mp - fixed;
        if (snap) {
            double ang = snapAngle(std::atan2(v.y(), v.x()), M_PI / 12);
            v = QPointF(std::cos(ang), std::sin(ang)) * len(v);
        }
        if (drag_ == Drag::ArrowHead) { a->x2 = fixed.x() + v.x(); a->y2 = fixed.y() + v.y(); }
        else { a->x1 = fixed.x() + v.x(); a->y1 = fixed.y() + v.y(); }
        break;
    }
    case Drag::ArrowCorner:
    case Drag::ArrowSegment: {
        if (!dragMoved_) break;
        doc_ = dragOrig_;
        Arrow* a = doc_.arrow(pressHit_.id);
        auto path = a->path();
        auto set = [&](int j, QPointF q) {
            if (j == 0) { a->x1 = q.x(); a->y1 = q.y(); }
            else if (j == int(path.size()) - 1) { a->x2 = q.x(); a->y2 = q.y(); }
            else a->via[j - 1] = q;
        };
        QPointF delta = mp - pressModel_;
        if (drag_ == Drag::ArrowCorner) {
            QPointF q = path[dragIndex_] + delta;
            if (snap) {
                // Line the corner up with its neighbours so legs stay straight.
                for (int nb : {dragIndex_ - 1, dragIndex_ + 1}) {
                    if (std::abs(q.x() - path[nb].x()) < 0.35) q.setX(path[nb].x());
                    if (std::abs(q.y() - path[nb].y()) < 0.35) q.setY(path[nb].y());
                }
            }
            set(dragIndex_, q);
        } else {
            // Slide the segment across itself: horizontal legs move up/down, vertical ones sideways.
            QPointF s = path[dragIndex_ + 1] - path[dragIndex_];
            QPointF shift = std::abs(s.x()) < 1e-6 ? QPointF(delta.x(), 0)
                            : std::abs(s.y()) < 1e-6 ? QPointF(0, delta.y()) : delta;
            set(dragIndex_, path[dragIndex_] + shift);
            set(dragIndex_ + 1, path[dragIndex_ + 1] + shift);
        }
        break;
    }
    case Drag::Rubber:
        rubber_ = QRectF(pressScreen_, pos).normalized();
        break;
    default: break;
    }
    update();
}

void Canvas::mouseReleaseEvent(QMouseEvent* e) {
    const QPointF pos = e->position();
    const QPointF mp = toModel(pos);
    const bool snap = !(e->modifiers() & Qt::AltModifier);
    const bool shift = e->modifiers() & Qt::ShiftModifier;
    Drag d = drag_;
    drag_ = Drag::None;
    curvedTarget_ = {};
    unsetCursor();
    if (spaceDown_) setCursor(Qt::OpenHandCursor);
    else if (mapMode_ || tool_ != Tool::Select) setCursor(tool_ == Tool::Text && !mapMode_ ? Qt::IBeamCursor : Qt::CrossCursor);

    auto clickSelect = [&](const QString& id) {
        if (shift) {
            if (selected_.contains(id)) selected_.remove(id);
            else selected_.insert(id);
        } else {
            selected_ = {id};
        }
        emit infoTargetChanged();
    };

    // A right click that didn't pan opens the menu for whatever is under the cursor.
    if (d == Drag::Pan && e->button() == Qt::RightButton && !dragMoved_) {
        preview_.clear();
        showContextMenu(pos);
        return;
    }

    switch (d) {
    case Drag::BondFromAtom: {
        const QString startId = pressHit_.id;
        if (!dragMoved_) {
            // A click on an atom of a structure that's already selected focuses that atom (orange):
            // keys then act on it, as when building a chain from the keyboard.
            const bool inSelection = selected_.contains(pressHit_.molId) || selected_.contains(startId);
            if (inSelection && !shift && !(e->modifiers() & Qt::AltModifier)) {
                stickyAtom_ = startId;
                updateHover(pos);
                update();
                emit status("Focused atom — keys act on it · [←] [↑] [→] [↓]: move to a neighbour · [Esc]: finish");
                break;
            }
            clickSelect((e->modifiers() & Qt::AltModifier) ? startId : pressHit_.molId);
            break;
        }
        auto hits = hitTest(pos);
        auto target = std::find_if(hits.begin(), hits.end(),
                                   [&](const Hit& x) { return x.kind == Hit::AtomHit && x.id != startId; });
        if (target != hits.end()) {
            QString to = target->id;
            edit("Add bond", [&](Document& doc) { edits::bondAtoms(doc, startId, to, 1); });
        } else if (preview_.size() > 2) {
            QPointF start = preview_.front();
            edit("Add chain", [&](Document& doc) { edits::addChain(doc, startId, start, mp, snap); });
        } else if (preview_.size() == 2) {
            QPointF end = preview_.back();
            edit("Add bond", [&](Document& doc) { edits::bondToPoint(doc, startId, end, 1); });
        }
        break;
    }
    case Drag::Chain: {
        if (!dragMoved_) {
            if (!shift) selected_.clear();
            emit infoTargetChanged();
            break;
        }
        auto hits = hitTest(pos);
        std::optional<QString> endAtom;
        auto target = std::find_if(hits.begin(), hits.end(), [](const Hit& x) { return x.kind == Hit::AtomHit; });
        if (target != hits.end()) endAtom = target->id;
        QPointF start = pressModel_;
        edit("Add chain", [&](Document& doc) { edits::addChain(doc, std::nullopt, start, mp, snap, endAtom); });
        break;
    }
    case Drag::Rotate: {
        Document after = doc_;
        doc_ = dragOrig_;
        rotateShown_ = 0;
        if (dragMoved_) undo_.push(new SnapshotCommand(this, "Rotate", dragOrig_, after));
        break;
    }
    case Drag::Move:
    case Drag::ArrowHead:
    case Drag::ArrowTail:
    case Drag::ArrowCorner:
    case Drag::ArrowSegment:
    case Drag::CurvedBulge:
    case Drag::CurvedC1:
    case Drag::CurvedC2:
    case Drag::CurvedFrom:
    case Drag::CurvedTo:
    case Drag::BracketCorner: {
        guides_.clear();
        if (!dragMoved_ && atomMove_) {
            // A click on a selected atom focuses it, as before: keys then act on it.
            doc_ = dragOrig_;
            if (selected_.contains(pressHit_.id) && !shift) {
                stickyAtom_ = pressHit_.id;
                updateHover(pos);
                emit status("Focused atom — keys act on it · [←] [↑] [→] [↓]: move to a neighbour · [Esc]: finish");
            } else {
                clickSelect(pressHit_.id);
            }
            break;
        }
        if (!dragMoved_) {
            doc_ = dragOrig_;
            const bool atomOnly = altDuplicate_ && pressHit_.kind == Hit::AtomHit;
            clickSelect(atomOnly || pressHit_.molId.isEmpty() ? pressHit_.id : pressHit_.molId);
            break;
        }
        Document after = doc_;
        doc_ = dragOrig_;
        const QString what = d == Drag::Move ? (altDuplicate_ ? "Duplicate" : atomMove_ ? "Move atom" : "Move")
                             : (d == Drag::CurvedBulge || d == Drag::CurvedC1 || d == Drag::CurvedC2) ? "Shape mechanism arrow"
                             : (d == Drag::CurvedFrom || d == Drag::CurvedTo) ? "Move mechanism arrow end"
                             : d == Drag::BracketCorner ? "Resize brackets"
                                                        : "Reshape arrow";
        undo_.push(new SnapshotCommand(this, what, dragOrig_, after));
        if (d == Drag::Move && altDuplicate_) { selected_ = moveSet_; emit infoTargetChanged(); }
        break;
    }
    case Drag::DrawCurved: {
        const bool half = shift;
        if (!dragMoved_) {
            // Click, click: the first click picks the start, the second the end.
            if (curvedPending_) finishCurved(pressHit_, pressModel_);
            else if (pressHit_.kind == Hit::AtomHit || pressHit_.kind == Hit::BondHit) {
                curvedFrom_ = endFor(pressHit_, pressModel_);
                curvedHalf_ = half;
                curvedPending_ = true;
                emit status("Mechanism arrow — {click} or [M]: where the electrons go · [Esc]: cancel");
            } else if (pressHit_.kind == Hit::CurvedHit) {
                clickSelect(pressHit_.id);
            } else {
                if (!shift) selected_.clear();
                emit infoTargetChanged();
            }
            break;
        }
        if (pressHit_.kind != Hit::AtomHit && pressHit_.kind != Hit::BondHit) break;
        auto hits = hitTest(pos);
        auto target = std::find_if(hits.begin(), hits.end(), [&](const Hit& x) {
            return x.kind != Hit::CurvedHit && x.id != pressHit_.id;
        });
        curvedFrom_ = endFor(pressHit_, pressModel_);
        curvedHalf_ = half;
        curvedPending_ = true;
        finishCurved(target != hits.end() ? *target : Hit{}, mp);
        break;
    }
    case Drag::Rubber: {
        if (!shift) selected_.clear();
        QRectF r(toPt(rubber_.topLeft()), toPt(rubber_.bottomRight()));
        for (const auto& m : doc_.molecules) {
            int inside = 0;
            for (const auto& a : m.atoms) if (r.contains(renderer_.toPt(a.pos()))) { selected_.insert(a.id); ++inside; }
            if (inside == (int)m.atoms.size() && inside > 0) {
                for (const auto& a : m.atoms) selected_.remove(a.id);
                selected_.insert(m.id);
            }
        }
        for (const auto& a : doc_.arrows) if (r.intersects(renderer_.arrowGeom(a, &doc_).bounds)) selected_.insert(a.id);
        for (const auto& t : doc_.texts) if (r.intersects(renderer_.textRect(t))) selected_.insert(t.id);
        for (const auto& b : doc_.brackets) if (r.contains(renderer_.bracketGeom(b).bounds)) selected_.insert(b.id);
        for (const auto& c : doc_.curved)
            if (const CurvedGeom g = renderer_.curvedGeom(c, doc_, overlay_); g.ok && r.contains(g.start) && r.contains(g.tip))
                selected_.insert(c.id);
        rubber_ = {};
        emit infoTargetChanged();
        break;
    }
    case Drag::MapLink:
        if (dragMoved_) finishMapLink(pos);
        break;
    case Drag::DrawArrow: {
        QPointF tail = pressModel_;
        QPointF head = preview_.size() == 2 ? preview_.back() : tail + QPointF(3, 0);  // a click: default length
        if (len(head - tail) < 0.5) head = tail + QPointF(3, 0);
        edit("Add arrow", [&](Document& doc) {
            QString id = edits::addArrow(doc, tail, 3.0);
            Arrow* a = doc.arrow(id);
            a->x2 = head.x();
            a->y2 = head.y();
        });
        break;
    }
    case Drag::None:
        if (pressHit_.kind == Hit::NumberHit) clickSelect(pressHit_.id);
        break;
    default: break;
    }
    preview_.clear();
    updateHover(pos);
    update();
}

void Canvas::mouseDoubleClickEvent(QMouseEvent* e) {
    if (tool_ == Tool::BentArrow) { finishBentArrow(); return; }
    updateHover(e->position());
    Hit h = hover();
    switch (h.kind) {
    case Hit::AtomHit:
        // Focus it (orange): keys then add to it, as when building a chain from the keyboard.
        // (Labels are typed with X, or right-click → Edit Label….)
        stickyAtom_ = h.id;
        updateHover(e->position());
        update();
        emit status("Focused atom — keys act on it · [←] [↑] [→] [↓]: move to a neighbour · [Esc]: finish");
        break;
    case Hit::BondHit: selected_ = {h.molId}; update(); break;
    case Hit::ArrowHit: editArrow(h.id); break;
    case Hit::TextHit: editText(h.id); break;
    case Hit::BracketHit: editBracketLabel(h.id, false); break;
    case Hit::NumberHit: editCompound(h.id); break;
    default: break;
    }
}

void Canvas::wheelEvent(QWheelEvent* e) {
    fitPending_ = false;
    // A trackpad (or other precise scrolling surface) scrolls in phases or pixels: two fingers pan, 1:1, whatever the
    // wheel setting, and Ctrl+scroll (how Windows reports a pinch) zooms. Pinches on macOS and Linux arrive as gestures.
    const bool precise = e->phase() != Qt::NoScrollPhase || !e->pixelDelta().isNull() ||
                         (e->device() && e->device()->type() == QInputDevice::DeviceType::TouchPad);
    if (precise) {
        if (e->modifiers() & Qt::ControlModifier) {
            zoomBy(std::pow(1.0015, e->angleDelta().y()), e->position());
            return;
        }
        pan_ += e->pixelDelta().isNull() ? QPointF(e->angleDelta()) * 0.5 : QPointF(e->pixelDelta());
        update();
        return;
    }
    if (e->modifiers() & Qt::ShiftModifier) {
        pan_ += QPointF(e->angleDelta().y(), e->angleDelta().x()) * 0.5;
        update();
        return;
    }
    // With "scroll wheel pans" on (trackpads), plain scrolling pans both ways and Ctrl+scroll zooms.
    if (wheelPans_ && !(e->modifiers() & Qt::ControlModifier)) {
        pan_ += QPointF(e->angleDelta().x(), e->angleDelta().y()) * 0.5;
        update();
        return;
    }
    zoomBy(std::pow(1.0015, e->angleDelta().y()), e->position());
}

void Canvas::leaveEvent(QEvent*) {
    mouseInside_ = false;
    if (drag_ == Drag::None) updateHover(lastMouse_);
}

bool Canvas::event(QEvent* e) {
    // Trackpad gestures: pinch zooms around the fingers; a two-finger double tap (smart zoom) zooms in on the spot,
    // or back out to the whole drawing if it was fitted.
    if (e->type() == QEvent::NativeGesture) {
        auto* g = static_cast<QNativeGestureEvent*>(e);
        switch (g->gestureType()) {
        case Qt::ZoomNativeGesture:
            zoomBy(1.0 + g->value(), g->position());
            return true;
        case Qt::SmartZoomNativeGesture:
            if (fitPending_) zoomBy(2.5, g->position());
            else zoomToFit();
            return true;
        default:
            break;
        }
    }
    // Tab cycles hover targets instead of moving focus.
    if (e->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(e);
        if (ke->key() == Qt::Key_Tab || ke->key() == Qt::Key_Backtab) {
            keyPressEvent(ke);
            return true;
        }
    }
    return QWidget::event(e);
}

// ---------------------------------------------------------------------------
// Keys

void Canvas::keyReleaseEvent(QKeyEvent* e) {
    if (e->key() == Qt::Key_Space && !e->isAutoRepeat()) {
        spaceDown_ = false;
        unsetCursor();
    }
}

void Canvas::keyPressEvent(QKeyEvent* e) {
    if (e->key() == Qt::Key_Space) {
        if (!e->isAutoRepeat()) { spaceDown_ = true; setCursor(Qt::OpenHandCursor); }
        return;
    }
    if (tool_ == Tool::BentArrow && !bentPts_.empty() &&
        (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter || e->key() == Qt::Key_Escape)) {
        if (e->key() == Qt::Key_Escape) bentPts_.clear();
        finishBentArrow();
        return;
    }
    if (e->key() == Qt::Key_Escape && inline_) {
        inline_->deleteLater();
        inline_ = nullptr;
        editingId_.clear();
        setFocus();
        update();
        return;
    }
    // Arrow keys nudge the selection.
    const QHash<int, QPointF> nudge = {{Qt::Key_Left, {-1, 0}}, {Qt::Key_Right, {1, 0}},
                                       {Qt::Key_Up, {0, -1}}, {Qt::Key_Down, {0, 1}}};
    if (nudge.contains(e->key()) && !stickyAtom_.isEmpty() && !(e->modifiers() & (Qt::ControlModifier | Qt::AltModifier))) {
        moveFocus(nudge[e->key()]);
        return;
    }
    if (nudge.contains(e->key()) && !(e->modifiers() & (Qt::ControlModifier | Qt::AltModifier))) {
        if (selected_.isEmpty()) return;
        QPointF dlt = nudge[e->key()] * ((e->modifiers() & Qt::ShiftModifier) ? 0.5 : 0.05);
        QSet<QString> ids = selected_;
        edit("Nudge", [&](Document& d) { edits::moveObjects(d, ids, dlt); }, 1);
        return;
    }

    QString key = Keymap::keyName(e);
    if (key.isEmpty()) { QWidget::keyPressEvent(e); return; }
    if (drag_ != Drag::None && key != "Escape") return;
    if (key == "Escape" && drag_ != Drag::None) {
        if (drag_ == Drag::Move || drag_ == Drag::ArrowHead || drag_ == Drag::ArrowTail || drag_ == Drag::ArrowCorner ||
            drag_ == Drag::ArrowSegment || drag_ == Drag::CurvedBulge || drag_ == Drag::CurvedC1 || drag_ == Drag::CurvedC2 ||
            drag_ == Drag::CurvedFrom || drag_ == Drag::CurvedTo || drag_ == Drag::Rotate)
            doc_ = dragOrig_;
        guides_.clear();
        drag_ = Drag::None;
        preview_.clear();
        update();
        return;
    }

    if (key == "Escape" && curvedPending_) {
        curvedPending_ = false;
        emit status("Mechanism arrow cancelled.");
        update();
        return;
    }
    if (key == "Escape" && !rotateIds_.isEmpty()) {
        rotateIds_.clear();
        update();
        return;
    }
    if (key == "Escape" && !stickyAtom_.isEmpty()) {
        // Ends a keyboard chain (and deselects, as Escape always does).
        stickyAtom_.clear();
        selected_.clear();
        updateHover(lastMouse_);
        update();
        emit infoTargetChanged();
        return;
    }

    Hit h = hover();
    QString target = (mouseInside_ || !stickyAtom_.isEmpty()) ? hoverTargetName(h) : QString();
    if (target.isEmpty() && !selected_.isEmpty()) {
        applyToSelection(key);
        return;
    }
    if (target.isEmpty()) target = "empty";
    QString action = keymap_.action(target, key);
    if (action.isEmpty()) { e->ignore(); return; }
    QPointF cursor = mouseInside_ ? toModel(lastMouse_) : toModel(QPointF(width() / 2.0, height() / 2.0));
    runAction(action, h, cursor);
}

void Canvas::applyToSelection(const QString& key) {
    QString any = keymap_.action("any", key);
    if (any == "delete") { deleteSelection(); return; }
    if (any == "rotate") { startRotate(); return; }
    if (any == "escape") {
        if (mapMode_) { setMapMode(false); return; }
        selected_.clear();
        update();
        emit infoTargetChanged();
        return;
    }

    QStringList atoms, bonds;
    for (const auto& m : doc_.molecules) {
        for (const auto& a : m.atoms) if (selected_.contains(a.id)) atoms << a.id;
        for (const auto& b : m.bonds) if (selected_.contains(b.id)) bonds << b.id;
    }
    QString aAct = keymap_.action("atom", key), bAct = keymap_.action("bond", key);
    auto verb = [](const QString& a) { return a.section(':', 0, 0); };
    auto arg = [](const QString& a) { return a.section(':', 1); };
    bool atomOk = !atoms.isEmpty() && QStringList{"element", "charge", "radical", "hcount"}.contains(verb(aAct));
    bool bondOk = !bonds.isEmpty() && QStringList{"order", "stereo", "flip", "line"}.contains(verb(bAct));
    if (!atomOk && !bondOk) {
        // Nothing applicable in the selection: treat as empty canvas.
        QString action = keymap_.action("empty", key);
        if (!action.isEmpty()) runAction(action, {}, mouseInside_ ? toModel(lastMouse_) : toModel(rect().center()));
        return;
    }
    edit("Edit selection", [&](Document& d) {
        if (atomOk)
            for (const auto& id : atoms) {
                if (verb(aAct) == "element") edits::setElement(d, id, arg(aAct));
                else if (verb(aAct) == "charge") edits::changeCharge(d, id, arg(aAct).toInt());
                else if (verb(aAct) == "hcount") {
                    if (arg(aAct) == "auto") edits::setHCount(d, id, -1);
                    else edits::changeHCount(d, id, arg(aAct).toInt(), overlay_.implicitH.value(id, 0));
                }
                else edits::toggleRadical(d, id);
            }
        if (bondOk)
            for (const auto& id : bonds) {
                if (verb(bAct) == "order") edits::setBondOrder(d, id, arg(bAct).toInt());
                else if (verb(bAct) == "flip") edits::flipBond(d, id);
                else if (verb(bAct) == "line") {
                    const QString l = arg(bAct);
                    edits::setBondLine(d, id, l == "dashed" ? BondLine::Dashed
                                              : l == "resonance" ? BondLine::Resonance : BondLine::Plain);
                }
                else {
                    QString s = arg(bAct);
                    edits::setStereo(d, id, s == "wedge" ? BondStereo::Wedge : s == "hash" ? BondStereo::Hash : BondStereo::Wavy);
                }
            }
    });
}

void Canvas::runAction(const QString& action, const Hit& h, QPointF cursor) {
    const QString verb = action.section(':', 0, 0);
    const QString arg = action.section(':', 1);
    const QString id = h.id;

    if (verb == "tool") {
        static const QHash<QString, Tool> tools = {{"select", Tool::Select}, {"chain", Tool::Chain}, {"arrow", Tool::Arrow},
                                                   {"bent", Tool::BentArrow}, {"text", Tool::Text},
                                                   {"mechanism", Tool::Mechanism}};
        if (tools.contains(arg)) setTool(tools[arg]);
        return;
    }
    if (verb == "mapmode") {
        setMapMode(!mapMode_);
        return;
    }
    if (verb == "rotate") {
        startRotate();
        return;
    }
    if (verb == "curved") {
        // First press: where the electrons come from (an atom, its lone pair, or a bond). Second: where they go.
        if (curvedPending_) { finishCurved(h, cursor); return; }
        if (h.kind != Hit::AtomHit && h.kind != Hit::BondHit) {
            emit status("Hover over the atom, lone pair or bond the electrons come from, then press M.");
            return;
        }
        curvedFrom_ = endFor(h, cursor);
        curvedHalf_ = arg == "half";
        curvedPending_ = true;
        emit status(QString("%1 arrow: hover where the electrons go and press M again (on empty canvas for a free end) · Esc cancels")
                        .arg(curvedHalf_ ? "Fishhook" : "Mechanism"));
        update();
        return;
    }
    if (verb == "cycle") {
        if (hits_.size() > 1) {
            hoverIndex_ = (hoverIndex_ + 1) % int(hits_.size());
            update();
            updateStatus();
            emit infoTargetChanged();
        }
        return;
    }
    if (verb == "escape") {
        if (mapMode_) { setMapMode(false); return; }
        selected_.clear();
        update();
        emit infoTargetChanged();
        return;
    }
    if (verb == "delete") {
        if (h.kind == Hit::None) { deleteSelection(); return; }
        if (h.kind == Hit::PlusHit) {
            removePlus(id);
            return;
        }
        if (h.kind == Hit::NumberHit) {
            edit("Remove number", [&](Document& d) {
                if (Molecule* m = d.molecule(id)) { m->number.clear(); m->numberManual = true; m->caption.clear(); }
            });
            return;
        }
        edit("Delete", [&](Document& d) { edits::remove(d, id); });
        return;
    }

    switch (h.kind) {
    case Hit::AtomHit:
        if (verb == "element") edit("Set element", [&](Document& d) { edits::setElement(d, id, arg); });
        else if (verb == "label") editLabel(id);
        else if (verb == "charge") edit("Charge", [&](Document& d) { edits::changeCharge(d, id, arg.toInt()); });
        else if (verb == "radical") edit("Radical", [&](Document& d) { edits::toggleRadical(d, id); });
        else if (verb == "hcount") {
            // Hydrogens by hand, charge untouched: one press adds or removes one from what is drawn.
            const int shown = overlay_.implicitH.value(id, 0);
            if (arg == "auto") edit("Hydrogens", [&](Document& d) { edits::setHCount(d, id, -1); });
            else edit("Hydrogens", [&](Document& d) { edits::changeHCount(d, id, arg.toInt(), shown); });
        }
        else if (verb == "grow") {
            // Lean toward the mouse (growBond ignores it when it's behind the chain end, so a mouse
            // left where the chain started doesn't curl the chain back).
            std::optional<QPointF> toward;
            const Molecule* m = doc_.moleculeOfAtom(id);
            if (m && steerToMouse_ && mouseInside_ && len(cursor - m->atom(id)->pos()) > 0.15) toward = cursor;
            QString newAtom;
            edit("Add bond", [&](Document& d) { newAtom = edits::growBond(d, id, arg.toInt(), toward); });
            if (!newAtom.isEmpty() && newAtom != id) {
                stickyAtom_ = newAtom;
                updateHover(lastMouse_);
                update();
            }
        }
        else if (verb == "ring" || verb == "benzene") {
            // Like a new bond, a ring hung off a chain leans toward the mouse.
            std::optional<QPointF> toward;
            const Molecule* m = doc_.moleculeOfAtom(id);
            if (m && steerToMouse_ && mouseInside_ && len(cursor - m->atom(id)->pos()) > 0.15) toward = cursor;
            bool benz = verb == "benzene";
            edit(benz ? "Add benzene" : "Add ring",
                 [&](Document& d) { edits::attachRing(d, id, benz ? 6 : arg.toInt(), benz, toward); });
        }
        else if (verb == "expand") {
            // A label expands to its structure; an atom of an expanded group collapses it back.
            const Molecule* m = doc_.moleculeOfAtom(id);
            QString anchor;
            for (const auto& g : m->groups) if (g.atoms.contains(id)) anchor = g.anchor;
            if (chem::canExpand(*m->atom(id))) {
                edit("Expand label", [&](Document& d) { chem::expandLabel(d, id); });
            } else if (!anchor.isEmpty()) {
                QString molId = m->id;
                edit("Collapse label", [&](Document& d) { edits::contractGroup(d, molId, anchor); });
                if (!stickyAtom_.isEmpty()) stickyAtom_ = anchor;  // the focused atom may be gone: back to the label
                updateHover(lastMouse_);
            } else {
                emit status("Nothing to expand here: this atom has no group label.");
            }
        }
        else if (verb == "group") {
            std::optional<QPointF> toward;
            const Molecule* m = doc_.moleculeOfAtom(id);
            if (m && steerToMouse_ && mouseInside_ && len(cursor - m->atom(id)->pos()) > 0.15) toward = cursor;
            edit("Add " + arg, [&](Document& d) { edits::attachGroup(d, id, arg, toward); });
        }
        else if (verb == "number") editCompound(h.molId);
        else if (verb == "lonepairs") {
            const int cap = analyses_.value(h.molId).lonePairs.value(id, 0);
            const Atom* a = doc_.moleculeOfAtom(id) ? doc_.moleculeOfAtom(id)->atom(id) : nullptr;
            if (cap <= 0) {
                emit status(QString("%1 has no lone pairs here: all its outer electrons are in bonds.")
                                .arg(a ? (a->label.isEmpty() ? a->el : a->label) : QString("This atom")));
                return;
            }
            edit("Lone pairs", [&](Document& d) { edits::cycleLonePairs(d, id, cap); });
        }
        return;
    case Hit::BondHit:
        if (verb == "order") edit("Bond order", [&](Document& d) { edits::setBondOrder(d, id, arg.toInt()); });
        else if (verb == "line") {
            const Molecule* m = doc_.moleculeOfBond(id);
            const Bond* b = m ? m->bond(id) : nullptr;
            const BondLine want = arg == "dashed" ? BondLine::Dashed : arg == "resonance" ? BondLine::Resonance : BondLine::Plain;
            // The same key again puts the plain lines back.
            const BondLine line = b && b->line == want ? BondLine::Plain : want;
            edit("Bond lines", [&](Document& d) { edits::setBondLine(d, id, line); });
        }
        else if (verb == "stereo") {
            BondStereo s = arg == "wedge" ? BondStereo::Wedge : arg == "hash" ? BondStereo::Hash : BondStereo::Wavy;
            edit("Bond stereo", [&](Document& d) { edits::setStereo(d, id, s); });
        } else if (verb == "flip") edit("Flip bond", [&](Document& d) { edits::flipBond(d, id); });
        else if (verb == "ring") edit("Fuse ring", [&](Document& d) { edits::fuseRing(d, id, arg.toInt(), false); });
        else if (verb == "benzene") edit("Fuse benzene", [&](Document& d) { edits::fuseRing(d, id, 6, true); });
        else if (verb == "number") editCompound(h.molId);
        return;
    case Hit::ArrowHit:
        if (verb == "annotate") editArrow(id);
        else if (verb == "kind") edit("Arrow kind", [&](Document& d) { edits::cycleArrowKind(d, id); });
        return;
    case Hit::TextHit:
        if (verb == "edit") editText(id);
        return;
    case Hit::BracketHit:
        if (verb == "edit") editBracketLabel(id, false);
        return;
    case Hit::CurvedHit:
        if (verb == "head") edit("Mechanism arrow head", [&](Document& d) { if (auto* c = d.curvedArrow(id)) c->half = !c->half; });
        else if (verb == "flip") {
            const CurvedArrow* c = doc_.curvedArrow(id);
            if (!c) return;
            if (c->shaped) {
                // A hand-set shape mirrors across the line between its ends.
                edit("Flip mechanism arrow", [&](Document& d) {
                    CurvedArrow* x = d.curvedArrow(id);
                    QPointF a, b;
                    if (!x || !d.resolve(x->from, &a) || !d.resolve(x->to, &b)) return;
                    const QPointF w = unit((b + x->toOff) - (a + x->fromOff));
                    auto mirror = [&](QPointF v) { return w * (2 * dot(v, w)) - v; };
                    x->c1 = mirror(x->c1);
                    x->c2 = mirror(x->c2);
                });
                return;
            }
            const double b = renderer_.curvedGeom(*c, doc_, overlay_).bulge;
            edit("Flip mechanism arrow", [&](Document& d) { if (auto* x = d.curvedArrow(id)) { x->bulge = -b; x->manual = true; } });
        }
        return;
    case Hit::NumberHit:
        if (verb == "edit") editCompound(id);
        return;
    default: break;
    }

    // Empty canvas: create something at the cursor.
    if (verb == "element") edit("Add atom", [&](Document& d) { edits::addAtom(d, cursor, arg); });
    else if (verb == "ring") edit("Add ring", [&](Document& d) { edits::placeRing(d, cursor, arg.toInt(), false); });
    else if (verb == "benzene") edit("Add benzene", [&](Document& d) { edits::placeRing(d, cursor, 6, true); });
    else if (verb == "group") edit("Add " + arg, [&](Document& d) { edits::setLabel(d, edits::addAtom(d, cursor), arg); });
    else if (verb == "arrow") edit("Add arrow", [&](Document& d) { edits::addArrow(d, cursor - QPointF(1.5, 0), 3.0); });
    else if (verb == "text") {
        bool ok = false;
        QString t = QInputDialog::getMultiLineText(this, "Add text", "Text:", {}, &ok);
        if (ok && !t.trimmed().isEmpty()) edit("Add text", [&](Document& d) { edits::addText(d, cursor, t); });
    }
}

// ---------------------------------------------------------------------------
// Inline editing and dialogs

void Canvas::startInlineEditor(const QString& initial, QPointF screenPos, std::function<void(const QString&)> done) {
    if (inline_) inline_->deleteLater();
    auto* le = new QLineEdit(this);
    inline_ = le;
    le->setText(initial);
    le->selectAll();
    QFont f = le->font();
    f.setPointSizeF(std::clamp(style_.fontSize * zoom_ * 0.75, 9.0, 28.0));
    le->setFont(f);
    le->setFixedWidth(160);
    le->move(int(screenPos.x() - 20), int(screenPos.y() - le->sizeHint().height() / 2));
    auto* completer = new QCompleter(labels::knownAbbreviations(), le);
    completer->setCaseSensitivity(Qt::CaseSensitive);
    le->setCompleter(completer);
    le->show();
    le->setFocus();
    auto finished = std::make_shared<bool>(false);
    auto commit = [this, le, done, finished]() {
        if (*finished) return;
        *finished = true;
        QString text = le->text();
        le->deleteLater();
        inline_ = nullptr;
        editingId_.clear();
        setFocus();
        done(text);
        update();
    };
    connect(le, &QLineEdit::returnPressed, this, commit);
    connect(le, &QLineEdit::editingFinished, this, commit);
}

void Canvas::editLabel(const QString& atomId) {
    const Molecule* m = doc_.moleculeOfAtom(atomId);
    if (!m) return;
    const Atom* a = m->atom(atomId);
    QString initial = !a->label.isEmpty() ? a->label : (a->el == "C" ? QString() : a->el);
    editingId_ = atomId;
    startInlineEditor(initial, modelToScreen(a->pos()), [this, atomId](const QString& text) {
        edit("Label", [&](Document& d) { edits::setLabel(d, atomId, text); });
    });
}

void Canvas::editCompound(const QString& molId) {
    const Molecule* m = doc_.molecule(molId);
    if (!m) return;
    QDialog dlg(this);
    dlg.setWindowTitle("Compound");
    auto* form = new QFormLayout;
    auto* number = new QLineEdit(m->number);
    auto* manual = new QCheckBox("Set number manually (otherwise numbered in scheme order)");
    manual->setChecked(m->numberManual);
    auto* caption = new QLineEdit(m->caption);
    caption->setPlaceholderText("e.g. 85% or 2.0 equiv");
    form->addRow("Number:", number);
    form->addRow("", manual);
    form->addRow("Caption:", caption);
    connect(number, &QLineEdit::textEdited, manual, [manual] { manual->setChecked(true); });
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    auto* lay = new QVBoxLayout(&dlg);
    lay->addLayout(form);
    lay->addWidget(buttons);
    if (dlg.exec() != QDialog::Accepted) return;
    QString num = number->text().trimmed(), cap = caption->text().trimmed();
    bool man = manual->isChecked();
    edit("Compound number", [&](Document& d) {
        Molecule* mm = d.molecule(molId);
        if (!mm) return;
        mm->number = num;
        mm->numberManual = man;
        mm->caption = cap;
        if (!man) edits::renumber(d);
    });
}

void Canvas::editArrow(const QString& arrowId) {
    const Arrow* a = doc_.arrow(arrowId);
    if (!a) return;
    QDialog dlg(this);
    dlg.setWindowTitle("Arrow");
    auto* kind = new QComboBox;
    const QStringList kinds = {"Forward", "Equilibrium", "Retrosynthesis", "Dashed", "Crossed (no reaction)", "Resonance"};
    kind->addItems(kinds);
    kind->setCurrentIndex(int(a->kind));
    auto* above = new QPlainTextEdit(a->above);
    auto* below = new QPlainTextEdit(a->below);
    above->setPlaceholderText("Reagents, e.g. NaOH, H2O");
    below->setPlaceholderText("Conditions, e.g. rt, 2 h");
    for (auto* t : {above, below}) t->setFixedHeight(70);
    auto* form = new QFormLayout;
    form->addRow("Kind:", kind);
    form->addRow("Above:", above);
    form->addRow("Below:", below);
    auto* formulas = new QCheckBox("Subscript formulas automatically (H2O → H₂O)");
    formulas->setChecked(!a->plainText);
    formulas->setToolTip("Off: the digits stay as typed, for names that only look like formulas — enzymes "
                         "(CYP3A4, ADH1), ligands and catalyst codes");
    auto* hint = new QLabel("One item per line. **bold** and *italic* work either way.");
    hint->setStyleSheet("color: gray");
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    auto* lay = new QVBoxLayout(&dlg);
    lay->addLayout(form);
    lay->addWidget(formulas);
    lay->addWidget(hint);
    lay->addWidget(buttons);
    dlg.resize(420, 0);
    if (dlg.exec() != QDialog::Accepted) return;
    ArrowKind k = ArrowKind(kind->currentIndex());
    QString ab = above->toPlainText().trimmed(), be = below->toPlainText().trimmed();
    const bool plain = !formulas->isChecked();
    edit("Arrow", [&](Document& d) {
        if (Arrow* x = d.arrow(arrowId)) { x->kind = k; x->above = ab; x->below = be; x->plainText = plain; }
    });
}

void Canvas::editText(const QString& textId) {
    TextBox* t = doc_.text(textId);
    if (!t) return;
    bool ok = false;
    QString text = QInputDialog::getMultiLineText(this, "Edit text", "Text:", t->text, &ok);
    if (!ok) return;
    edit("Edit text", [&](Document& d) {
        if (text.trimmed().isEmpty()) edits::remove(d, textId);
        else if (TextBox* x = d.text(textId)) x->text = text;
    });
}

// ---------------------------------------------------------------------------
// Commands

void Canvas::cleanStructure() {
    QStringList targets;
    Hit h = hover();
    if (!h.molId.isEmpty()) targets << h.molId;
    else {
        for (const auto& m : doc_.molecules) {
            bool sel = selected_.contains(m.id);
            for (const auto& a : m.atoms) sel |= selected_.contains(a.id);
            if (sel) targets << m.id;
        }
        if (targets.isEmpty()) for (const auto& m : doc_.molecules) targets << m.id;
    }
    if (targets.isEmpty()) return;

    if (targets.size() == 1) {
        // One structure: pressing Clean again steps through orientations, all as one undo step.
        const QString id = targets.front();
        if (cycle_.mol == id && cycle_.undoIndex == undo_.index() && cycle_.variants.size() > 1) {
            cycle_.index = (cycle_.index + 1) % int(cycle_.variants.size());
            const Molecule v = cycle_.variants[cycle_.index];
            edit("Clean structure", [&](Document& d) {
                if (Molecule* m = d.molecule(id)) { m->atoms = v.atoms; m->bonds = v.bonds; }
            }, cycle_.mergeKey);
            cycle_.undoIndex = undo_.index();
            emit status(QString("Clean: %1 (%2 of %3) — press Ctrl+L again for the next orientation")
                            .arg(cycle_.names[cycle_.index]).arg(cycle_.index + 1).arg(cycle_.variants.size()));
            return;
        }
        Molecule cleaned = *doc_.molecule(id);
        chem::cleanup(cleaned);
        std::vector<Molecule> variants{cleaned};
        QStringList names{"standard layout"};
        QString refName;
        QString ref = alignReference(id, &refName);
        if (!ref.isEmpty()) {
            Molecule aligned = cleaned;
            if (chem::alignTo(aligned, *doc_.molecule(ref))) {
                variants.push_back(aligned);
                names << "matching " + refName;
            }
        }
        const QStringList turns = {"long axis across", "flipped", "turned over", "turned over, flipped",
                                   "upright", "upright, flipped", "upright, turned", "upright, turned, flipped"};
        auto vs = edits::orientationVariants(cleaned);
        for (size_t i = 0; i < vs.size(); ++i) {
            variants.push_back(vs[i]);
            names << (i < size_t(turns.size()) ? turns[int(i)] : QString("orientation %1").arg(i + 1));
        }
        cycle_ = {id, -1, 0, 4000 + (++cycleSerial_ % 1000), variants, names};
        edit("Clean structure", [&](Document& d) {
            if (Molecule* m = d.molecule(id)) { m->atoms = cleaned.atoms; m->bonds = cleaned.bonds; }
        }, cycle_.mergeKey);
        cycle_.undoIndex = undo_.index();
        emit status(QString("Clean: standard layout (1 of %1) — press Ctrl+L again to try other orientations%2")
                        .arg(variants.size()).arg(ref.isEmpty() ? QString() : ", including one matching " + refName));
        return;
    }
    edit("Clean structure", [&](Document& d) {
        for (const auto& id : targets)
            if (Molecule* m = d.molecule(id)) chem::cleanup(*m);
    });
}

void Canvas::arrangeScheme() {
    if (doc_.arrows.empty()) {
        emit status("Arrange scheme needs at least one arrow between structures.");
        return;
    }
    // With a selection, only that part is tidied; the rest stays where you put it.
    QSet<QString> only;
    for (const auto& id : selected_) {
        if (const Molecule* m = doc_.moleculeOfAtom(id)) only.insert(m->id);
        else only.insert(id);
    }
    edit(only.isEmpty() ? "Arrange scheme" : "Arrange selection", [&](Document& d) {
        edits::buildScheme(d);
        layout::layoutSchemes(d, renderer_, overlay_, only.isEmpty() ? nullptr : &only, orthogonalArrange_);
    });
    if (!only.isEmpty()) emit status("Arranged the selected part; everything else was left where it was.");
    else if (orthogonalArrange_) emit status("Arranged on a grid: every arrow runs across or down the page.");
}

std::vector<Step> Canvas::inferredSteps() const {
    // The document's scheme if it has one, else one read from the drawing (without changing it).
    Document tmp = doc_;
    if (tmp.schemes.empty()) edits::buildScheme(tmp);
    std::vector<Step> out;
    for (const auto& s : tmp.schemes) out.insert(out.end(), s.steps.begin(), s.steps.end());
    return out;
}

QString Canvas::alignReference(const QString& molId, QString* name, bool* isReactant) const {
    // A product lines up with its biggest reactant; failing that, a reactant with its biggest product.
    auto biggest = [&](const QStringList& ids) {
        QString best;
        size_t n = 0;
        for (const auto& id : ids)
            if (const Molecule* m = doc_.molecule(id); m && id != molId && m->atoms.size() > n) { n = m->atoms.size(); best = id; }
        return best;
    };
    auto describe = [&](const QString& id) {
        const Molecule* m = doc_.molecule(id);
        QString n = m && !m->number.isEmpty() ? m->number : QString("the neighbouring structure");
        return n.remove('*');
    };
    for (const auto& st : inferredSteps())
        if (st.products.contains(molId)) {
            QString ref = biggest(st.reactants);
            if (!ref.isEmpty()) {
                if (name) *name = describe(ref);
                if (isReactant) *isReactant = true;
                return ref;
            }
        }
    for (const auto& st : inferredSteps())
        if (st.reactants.contains(molId)) {
            QString ref = biggest(st.products);
            if (!ref.isEmpty()) {
                if (name) *name = describe(ref);
                if (isReactant) *isReactant = false;
                return ref;
            }
        }
    return {};
}

void Canvas::alignToNeighbour(const QString& molId, const QString& refId) {
    const Molecule* m0 = doc_.molecule(molId);
    const Molecule* r = doc_.molecule(refId);
    if (!m0 || !r) return;
    Molecule aligned = *m0;  // try first, so a failure leaves no empty undo step
    if (!chem::alignTo(aligned, *r)) {
        emit status("Those structures don't share enough to line up.");
        return;
    }
    edit("Align structure", [&](Document& d) {
        if (Molecule* m = d.molecule(molId)) { m->atoms = aligned.atoms; m->bonds = aligned.bonds; }
    });
}

void Canvas::alignAllProducts() {
    // Down the pathway in order, so each product follows the one before it.
    QSet<QString> only;
    for (const auto& id : selected_) {
        if (const Molecule* m = doc_.moleculeOfAtom(id)) only.insert(m->id);
        else only.insert(id);
    }
    const auto steps = inferredSteps();
    int aligned = 0;
    edit("Align products to reactants", [&](Document& d) {
        for (const auto& st : steps) {
            QString ref;
            size_t n = 0;
            for (const auto& id : st.reactants)
                if (const Molecule* m = d.molecule(id); m && m->atoms.size() > n) { n = m->atoms.size(); ref = id; }
            if (ref.isEmpty()) continue;
            for (const auto& p : st.products) {
                if (!only.isEmpty() && !only.contains(p)) continue;
                if (Molecule* m = d.molecule(p); m && chem::alignTo(*m, *d.molecule(ref))) ++aligned;
            }
        }
    });
    emit status(aligned ? QString("Lined up %1 product%2 with %3 reactant%2.").arg(aligned).arg(aligned == 1 ? "" : "s").arg(aligned == 1 ? "its" : "their")
                        : QString("No products to line up: draw arrows between structures first."));
}
void Canvas::numberCompounds() {
    edit("Number compounds", [&](Document& d) {
        for (auto& m : d.molecules) m.numberManual = false;
        edits::renumber(d);
    });
}

void Canvas::insertMolecules(const std::vector<Molecule>& mols, std::optional<QPointF> where) {
    if (mols.empty()) return;
    QPointF at = where ? *where : mouseInside_ ? toModel(lastMouse_) : toModel(rect().center());
    QStringList ids;
    edit("Insert structure", [&](Document& d) { ids = edits::insertMolecules(d, mols, at); });
    selected_ = QSet<QString>(ids.begin(), ids.end());
    update();
}

void Canvas::insertSmiles(const QString& smiles, std::optional<QPointF> at) {
    QString err;
    if (auto m = chem::fromSmiles(smiles, &err)) insertMolecules({*m}, at);
    else emit status("Could not read SMILES: " + err);
}

void Canvas::selectAll() {
    selected_.clear();
    for (const auto& m : doc_.molecules) selected_.insert(m.id);
    for (const auto& a : doc_.arrows) selected_.insert(a.id);
    for (const auto& t : doc_.texts) selected_.insert(t.id);
    for (const auto& c : doc_.curved) selected_.insert(c.id);
    for (const auto& b : doc_.brackets) selected_.insert(b.id);
    update();
    emit infoTargetChanged();
}

void Canvas::deleteSelection() {
    if (selected_.isEmpty()) return;
    QSet<QString> ids = selected_;
    edit("Delete", [&](Document& d) {
        for (const auto& id : ids) edits::remove(d, id);
    });
    selected_.clear();
}

void Canvas::copy() {
    Document sub = io::subset(doc_, selected_);
    if (sub.empty()) return;
    QApplication::clipboard()->setMimeData(io::mimeData(sub, renderer_, overlay_));
    emit status("Copied as image, SVG and SMILES.");
}

void Canvas::cut() {
    copy();
    deleteSelection();
}

QPointF Canvas::defaultInsertPoint() const {
    return mouseInside_ ? toModel(lastMouse_) : toModel(rect().center());
}

void Canvas::insertDocument(const Document& source, QPointF at, const QString& undoText, bool withSchemes) {
    const Document* src = &source;
    QSet<QString> newIds;
    edit(undoText, [&](Document& d) {
        QRectF b;
        for (const auto& m : src->molecules) b |= m.bounds().adjusted(-0.01, -0.01, 0.01, 0.01);
        for (const auto& a : src->arrows) b |= QRectF(a.tail(), a.head()).normalized().adjusted(-0.01, -0.01, 0.01, 0.01);
        for (const auto& t : src->texts) b |= QRectF(t.x, t.y, 0.01, 0.01);
        for (const auto& k : src->brackets) b |= k.rect();
        QPointF off = at - b.center();
        QHash<QString, QString> atomIds, bondIds, molIds, arrowIds;
        for (auto m : src->molecules) {
            QHash<QString, QString> ren;
            for (auto& a : m.atoms) ren[a.id] = d.newId("a");
            atomIds.insert(ren);
            m.renameAtoms(ren);
            for (auto& bd : m.bonds) { QString nid = d.newId("b"); bondIds[bd.id] = nid; bd.id = nid; }
            const QString oldId = m.id;
            m.id = d.newId("m");
            molIds[oldId] = m.id;
            m.translate(off);
            newIds.insert(m.id);
            d.molecules.push_back(m);
        }
        for (auto a : src->arrows) { const QString oldId = a.id; a.id = d.newId("r"); arrowIds[oldId] = a.id; a.translate(off); newIds.insert(a.id); d.arrows.push_back(a); }
        for (auto t : src->texts) { t.id = d.newId("t"); t.x += off.x(); t.y += off.y(); newIds.insert(t.id); d.texts.push_back(t); }
        for (auto k : src->brackets) { k.id = d.newId("k"); k.translate(off); newIds.insert(k.id); d.brackets.push_back(k); }
        QSet<QString> srcCurved;
        for (const auto& c : src->curved) srcCurved.insert(c.id);
        newIds.unite(edits::copyCurved(d, src->curved, atomIds, bondIds, off, srcCurved));
        if (withSchemes) {
            for (auto sc : src->schemes) {
                auto remap = [&](QStringList& l) { for (auto& id : l) id = molIds.value(id); l.removeAll(QString()); };
                sc.id = d.newId("s");
                for (auto& st : sc.steps) {
                    remap(st.reactants); remap(st.agents); remap(st.products); remap(st.noPlus);
                    st.arrow = arrowIds.value(st.arrow);
                }
                d.schemes.push_back(sc);
            }
            d.pruneSchemes();
        }
    });
    selected_ = newIds;
    update();
}

void Canvas::paste() {
    const QMimeData* mime = QApplication::clipboard()->mimeData();
    if (!mime) return;
    QPointF at = mouseInside_ ? toModel(lastMouse_) : toModel(rect().center());
    if (mime->hasFormat(io::kMimeType)) {
        if (auto src = io::fromJson(mime->data(io::kMimeType))) insertDocument(*src, at, "Paste");
        return;
    }
    if (mime->hasText()) {
        QString err;
        auto mols = chem::fromText(mime->text(), &err);
        if (mols.empty()) emit status("Clipboard text is not a SMILES, InChI or MOL block." + (err.isEmpty() ? QString() : " (" + err + ")"));
        else insertMolecules(mols);
    }
}

void Canvas::zoomBy(double factor, QPointF anchor) {
    if (anchor.isNull()) anchor = rect().center();
    fitPending_ = false;
    double nz = std::clamp(zoom_ * factor, 0.15, 30.0);
    pan_ = anchor - (anchor - pan_) * (nz / zoom_);
    zoom_ = nz;
    if (inline_) inline_->deleteLater();
    update();
}

void Canvas::resetZoom() {
    fitPending_ = false;
    zoom_ = 2.0 * 15.0 / style_.bondLength;
    pan_ = QPointF(60, 60);
    update();
}

void Canvas::zoomToFit() {
    QRectF b = renderer_.documentBounds(doc_, overlay_);
    if (b.isNull()) { resetZoom(); return; }
    fitPending_ = true;  // stay fitted through resizes until the user pans, zooms or edits
    if (width() < 10) return;
    b.adjust(-20, -20, 20, 20);
    zoom_ = std::clamp(std::min(width() / b.width(), height() / b.height()), 0.15, 4.0 * 15.0 / style_.bondLength);
    pan_ = QPointF(width() / 2.0, height() / 2.0) - b.center() * zoom_;
    update();
}

void Canvas::goTo(const Warning& w) {
    QString t = w.target();
    if (t == "style") return;
    selected_ = {t};
    QPointF c;
    if (const Molecule* m = doc_.moleculeOfAtom(t)) c = renderer_.toPt(m->atom(t)->pos());
    else if (Molecule* m = doc_.moleculeOfBond(t)) {
        const Bond* b = m->bond(t);
        c = renderer_.toPt((m->atom(b->a)->pos() + m->atom(b->b)->pos()) / 2);
    } else if (const Arrow* a = doc_.arrow(t)) c = renderer_.toPt((a->tail() + a->head()) / 2);
    else if (const Molecule* m = doc_.molecule(t)) c = renderer_.toPt(m->center());
    pan_ = QPointF(width() / 2.0, height() / 2.0) - c * zoom_;
    update();
    emit infoTargetChanged();
}

void Canvas::setStyleName(const QString& name) {
    if (name == doc_.styleName && doc_.styleText.isEmpty()) return;
    edit("Change style", [&](Document& d) { d.styleName = name; d.styleText.clear(); });
}

void Canvas::setStyleText(const QString& text) {
    QString name = styles::declaredName(text);
    if (text == doc_.styleText) return;
    edit("Edit style", [&](Document& d) {
        d.styleText = text;
        if (!name.isEmpty()) d.styleName = name;
    }, 2);
}

void Canvas::setStepLetters(bool on) {
    if (doc_.stepLetters == on) return;
    edit(on ? "Show step letters" : "Hide step letters", [&](Document& d) { d.stepLetters = on; });
}

void Canvas::setShowMaps(bool on) {
    if (doc_.showMaps == on) return;
    edit(on ? "Show atom maps" : "Hide atom maps", [&](Document& d) { d.showMaps = on; });
}

QSet<QString> Canvas::transformTargets(const Hit& h) const {
    // The hovered object, or the whole selection when the hovered object is part of it.
    QString obj = h.molId.isEmpty() ? h.id : h.molId;
    if (!selected_.contains(obj)) return {obj};
    QSet<QString> out;
    for (const auto& id : selected_) {
        if (const Molecule* m = doc_.moleculeOfAtom(id)) out.insert(m->id);  // an atom stands for its molecule
        else out.insert(id);
    }
    return out;
}

void Canvas::showContextMenu(QPointF screen) {
    updateHover(screen);
    Hit h = hover();
    QMenu menu(this);
    const QPointF cursor = toModel(screen);

    // Duplicate and stacking order, for anything that can be selected.
    auto addArrange = [&](QMenu* into, const QSet<QString>& ids) {
        into->addAction("Duplicate", this, [this, ids] {
            QSet<QString> copies;
            edit("Duplicate", [&](Document& d) { copies = edits::duplicate(d, ids, QPointF(1.0, 1.0)); });
            selected_ = copies;
            update();
            emit infoTargetChanged();
        });
        into->addAction("Bring to Front", this, [this, ids] { edit("Bring to front", [&](Document& d) { edits::restack(d, ids, true); }); });
        into->addAction("Send to Back", this, [this, ids] { edit("Send to back", [&](Document& d) { edits::restack(d, ids, false); }); });
        if (ids.size() >= 2) {
            auto* al = into->addMenu("Align and Distribute");
            const QList<QPair<QString, snap::Align>> modes = {
                {"Align Left", snap::Align::Left}, {"Align Centre", snap::Align::HCenter}, {"Align Right", snap::Align::Right},
                {"Align Top", snap::Align::Top}, {"Align Middle", snap::Align::VCenter}, {"Align Bottom", snap::Align::Bottom},
                {"Distribute Horizontally", snap::Align::DistributeH}, {"Distribute Vertically", snap::Align::DistributeV}};
            for (int i = 0; i < modes.size(); ++i) {
                if (i == 3 || i == 6) al->addSeparator();
                const snap::Align mode = modes[i].second;
                QAction* act = al->addAction(modes[i].first, this, [this, ids, mode] { alignIds(ids, mode); });
                act->setEnabled(i < 6 || ids.size() >= 3);
            }
        }
    };

    auto addTransforms = [&](QMenu* into, const QSet<QString>& ids) {
        struct T { const char* name; double a, b, c, d; };
        const T ts[] = {{"Flip Horizontal", -1, 0, 0, 1}, {"Flip Vertical", 1, 0, 0, -1},
                        {"Rotate 90° Clockwise", 0, -1, 1, 0}, {"Rotate 90° Counter-clockwise", 0, 1, -1, 0},
                        {"Rotate 180°", -1, 0, 0, -1}};
        for (const auto& t : ts) {
            QString name = t.name;
            into->addAction(name, this, [this, ids, t, name] {
                edit(name, [&](Document& d) { edits::transformObjects(d, ids, t.a, t.b, t.c, t.d); });
            });
        }
        into->addAction("Rotate Freely…", this, [this, ids] { startRotateOn(ids); });
    };

    if (!h.molId.isEmpty() && h.kind != Hit::NumberHit) {
        const Molecule* m = doc_.molecule(h.molId);
        const QSet<QString> ids = transformTargets(h);
        const QString molId = h.molId;

        if (h.kind == Hit::AtomHit) {
            const Atom* a = m->atom(h.id);
            const QString atomId = h.id;
            if (chem::canExpand(*a)) {
                menu.addAction(QString("Show %1 as Structure").arg(a->label), this, [this, atomId, label = a->label] {
                    edit("Expand " + label, [&](Document& d) { chem::expandLabel(d, atomId); });
                });
            }
            if (const Group* g = m->groupOf(atomId)) {
                menu.addAction(QString("Show as Label (%1)").arg(g->label), this, [this, molId, anchor = g->anchor, label = g->label] {
                    edit("Collapse to " + label, [&](Document& d) { edits::contractGroup(d, molId, anchor); });
                });
            }
            menu.addAction("Edit Label…", this, [this, atomId] { editLabel(atomId); });
            menu.addAction("Mechanism Arrow From Here", this, [this, h, cursor] { runAction("curved:full", h, cursor); });
            auto* am = menu.addMenu("Atom");
            const QList<QPair<QString, int>> charges = {{"Charge +1", 1}, {QString("Charge ") + QChar(0x2212) + "1", -1}, {"Neutral", 0}};
            for (const auto& entry : charges) {
                const QString label = entry.first;
                const int q = entry.second;
                QAction* act = am->addAction(label, this, [this, atomId, q] { edit("Charge", [&](Document& d) { edits::setCharge(d, atomId, q); }); });
                act->setCheckable(true);
                act->setChecked(a->charge == q);
            }
            QAction* rad = am->addAction("Radical", this, [this, atomId] { edit("Radical", [&](Document& d) { edits::toggleRadical(d, atomId); }); });
            rad->setCheckable(true);
            rad->setChecked(a->radical != 0);
            am->addSeparator();
            const int curIso = a->isotope, curMap = a->map;
            const QString el = a->el;
            am->addAction(curIso ? QString("Isotope (%1%2)…").arg(curIso).arg(el) : QString("Isotope…"), this, [this, atomId, curIso, el] {
                bool ok = false;
                int v = QInputDialog::getInt(this, "Isotope", QString("Mass number for %1 (0 = natural; 13 for carbon-13):").arg(el),
                                             curIso, 0, 300, 1, &ok);
                if (ok) edit("Isotope", [&](Document& d) { edits::setIsotope(d, atomId, v); });
            });
            am->addAction(curMap ? QString("Map Number (%1)…").arg(curMap) : QString("Map Number…"), this, [this, atomId, curMap] {
                bool ok = false;
                int v = QInputDialog::getInt(this, "Map number", "Reaction atom-map number (0 = unmapped):", curMap, 0, 999, 1, &ok);
                if (ok) edit("Map number", [&](Document& d) { edits::setMapNumber(d, atomId, v); });
            });
            {
                auto* lp = am->addMenu("Lone Pairs");
                const int cap = analyses_.value(molId).lonePairs.value(atomId, 0);
                lp->setEnabled(cap > 0);
                if (cap <= 0) lp->setTitle("Lone Pairs (none)");
                for (int n = 0; n <= cap; ++n) {
                    QAction* act = lp->addAction(n == 0 ? QString("None") : QString::number(n), this, [this, atomId, n] {
                        edit("Lone pairs", [&](Document& d) { edits::setLonePairs(d, atomId, n); });
                    });
                    act->setCheckable(true);
                    act->setChecked(a->lonePairs == n);
                }
            }
            if (a->label.isEmpty()) {
                // Hydrogens by hand, charge untouched: for a resonance form or a delocalized ion,
                // where the valence rules can't guess how many to write.
                auto* hm = am->addMenu("Hydrogens");
                const int curH = a->hCount;
                QAction* autoH = hm->addAction("Automatic", this, [this, atomId] {
                    edit("Hydrogens", [&](Document& d) { edits::setHCount(d, atomId, -1); });
                });
                autoH->setCheckable(true);
                autoH->setChecked(curH < 0);
                hm->addSeparator();
                for (int n = 0; n <= 4; ++n) {
                    QAction* act = hm->addAction(n == 0 ? QString("None") : QString("%1 H").arg(n), this, [this, atomId, n] {
                        edit("Hydrogens", [&](Document& d) { edits::setHCount(d, atomId, n); });
                    });
                    act->setCheckable(true);
                    act->setChecked(curH == n);
                }
            }
            if (a->label.isEmpty()) {
                am->addSeparator();
                QAction* addH = am->addAction("Add Explicit H", this, [this, atomId] {
                    edit("Add explicit H", [&](Document& d) { edits::addExplicitH(d, atomId); });
                });
                addH->setEnabled(overlay_.implicitH.value(atomId, 0) > 0);
                bool anyH = false;
                for (const auto& nb : m->neighbors(atomId)) anyH |= m->atom(nb)->el == "H" && m->atom(nb)->label.isEmpty();
                if (anyH)
                    am->addAction("Remove Explicit H", this, [this, atomId] {
                        edit("Remove explicit H", [&](Document& d) { edits::removeExplicitH(d, atomId); });
                    });
            }
            menu.addSeparator();
        }
        if (h.kind == Hit::BondHit) {
            const QString bondId = h.id;
            auto* bm = menu.addMenu("Bond");
            bm->addAction("Single", this, [this, bondId] { edit("Bond order", [&](Document& d) { edits::setBondOrder(d, bondId, 1); }); });
            bm->addAction("Double", this, [this, bondId] { edit("Bond order", [&](Document& d) { edits::setBondOrder(d, bondId, 2); }); });
            bm->addAction("Triple", this, [this, bondId] { edit("Bond order", [&](Document& d) { edits::setBondOrder(d, bondId, 3); }); });
            bm->addSeparator();
            bm->addAction("Wedge", this, [this, bondId] { edit("Bond stereo", [&](Document& d) { edits::setStereo(d, bondId, BondStereo::Wedge); }); });
            bm->addAction("Hash", this, [this, bondId] { edit("Bond stereo", [&](Document& d) { edits::setStereo(d, bondId, BondStereo::Hash); }); });
            bm->addAction("Wavy", this, [this, bondId] { edit("Bond stereo", [&](Document& d) { edits::setStereo(d, bondId, BondStereo::Wavy); }); });
            bm->addSeparator();
            {
                const BondLine curLine = m->bond(bondId) ? m->bond(bondId)->line : BondLine::Plain;
                const QList<QPair<QString, BondLine>> lines = {
                    {"Plain Lines", BondLine::Plain},
                    {"Dashed (Partial Bond)", BondLine::Dashed},
                    {QString("Resonance (Half Bond, 1") + QChar(0x00bd) + ")", BondLine::Resonance}};
                for (const auto& entry : lines) {
                    const QString label = entry.first;
                    const BondLine line = entry.second;
                    QAction* act = bm->addAction(label, this, [this, bondId, line] {
                        edit("Bond lines", [&](Document& d) { edits::setBondLine(d, bondId, line); });
                    });
                    act->setCheckable(true);
                    act->setChecked(curLine == line);
                }
            }
            bm->addSeparator();
            bm->addAction("Flip", this, [this, bondId] { edit("Flip bond", [&](Document& d) { edits::flipBond(d, bondId); }); });
            menu.addAction("Align Bond Horizontally", this, [this, bondId] {
                edit("Align bond", [&](Document& d) { edits::alignBond(d, bondId, false); });
            });
            menu.addAction("Align Bond Vertically", this, [this, bondId] {
                edit("Align bond", [&](Document& d) { edits::alignBond(d, bondId, true); });
            });
            menu.addAction("Mechanism Arrow From Here", this, [this, h, cursor] { runAction("curved:full", h, cursor); });
            menu.addSeparator();
        }
        addTransforms(&menu, ids);
        menu.addSeparator();
        menu.addAction("Brackets Around It", this, [this] { addBracketsAroundSelection(); });
        menu.addAction("Clean Structure", this, [this, ids] {
            edit("Clean structure", [&](Document& d) {
                for (const auto& id : ids) if (Molecule* mm = d.molecule(id)) chem::cleanup(*mm);
            });
        });
        {
            QString refName;
            bool isReactant = true;
            QString ref = alignReference(molId, &refName, &isReactant);
            if (!ref.isEmpty())
                menu.addAction(QString("Align to %1 (%2)").arg(isReactant ? "Reactant" : "Product", refName), this,
                               [this, molId, ref] { alignToNeighbour(molId, ref); });
        }
        bool anyLabel = false, anyGroup = !m->groups.empty();
        for (const auto& a : m->atoms) anyLabel |= chem::canExpand(a);
        if (anyLabel)
            menu.addAction("Show All Labels as Structures", this, [this, molId] {
                edit("Expand labels", [&](Document& d) {
                    QStringList atoms;
                    for (const auto& a : d.molecule(molId)->atoms) if (chem::canExpand(a)) atoms << a.id;
                    for (const auto& id : atoms) chem::expandLabel(d, id);
                });
            });
        if (anyGroup)
            menu.addAction("Collapse All to Labels", this, [this, molId] {
                edit("Collapse labels", [&](Document& d) {
                    QStringList anchors;
                    for (const auto& g : d.molecule(molId)->groups) anchors << g.anchor;
                    for (const auto& a : anchors) if (d.molecule(molId)) edits::contractGroup(d, molId, a);
                });
            });
        // Group as label: the selected atoms of this structure (all of them if the whole structure is selected).
        {
            QSet<QString> atoms;
            if (selected_.contains(molId)) for (const auto& at : m->atoms) atoms.insert(at.id);
            else for (const auto& at : m->atoms) if (selected_.contains(at.id)) atoms.insert(at.id);
            if (!atoms.isEmpty())
                menu.addAction(QString("Group %1 Atom%2 as Label…").arg(atoms.size()).arg(atoms.size() == 1 ? "" : "s"), this, [this, atoms] {
                    bool ok = false;
                    QString label = QInputDialog::getText(this, "Group as label",
                                                          "Label for the selected atoms (Boc, R1, Ar…):", QLineEdit::Normal, {}, &ok);
                    if (!ok || label.trimmed().isEmpty()) return;
                    QString err;
                    Document probe = doc_;
                    if (edits::groupAsLabel(probe, atoms, label, &err).isEmpty()) { emit status(err); return; }
                    edit("Group as label", [&](Document& d) { edits::groupAsLabel(d, atoms, label); });
                    selected_.clear();
                    update();
                });
        }
        // Per-structure display toggles (apply to every structure in `ids`).
        auto toggle = [&](const QString& name, bool on, bool Molecule::*flag) {
            QAction* act = menu.addAction(name, this, [this, ids, on, flag, name] {
                edit(name, [&](Document& d) {
                    for (const auto& id : ids) if (Molecule* mm = d.molecule(id)) mm->*flag = !on;
                });
            });
            act->setCheckable(true);
            act->setChecked(on);
        };
        menu.addSeparator();
        toggle("Show Stereo Labels (R/S, E/Z)", m->showStereo, &Molecule::showStereo);
        toggle("Show All Carbons", m->showCarbons, &Molecule::showCarbons);
        if (!overlay_.aromaticRings.value(molId).empty()) {
            auto* arom = menu.addMenu("Aromatic Rings");
            const QList<QPair<QString, QString>> modes = {{"Style Default", ""}, {"Alternating Double Bonds", "kekule"}, {"Circles", "circles"}};
            for (const auto& entry : modes) {
                const QString label = entry.first, key = entry.second;
                QAction* act = arom->addAction(label, this, [this, ids, key] {
                    edit("Aromatic rings", [&](Document& d) { for (const auto& id : ids) if (Molecule* mm = d.molecule(id)) mm->aromatic = key; });
                });
                act->setCheckable(true);
                act->setChecked(m->aromatic == key);
            }
        }
        menu.addSeparator();
        menu.addAction("Compound Name / Number…", this, [this, molId] { editCompound(molId); });
        auto* copyAs = menu.addMenu("Copy As");
        const Molecule copy = *m;
        copyAs->addAction("SMILES", this, [copy] { QApplication::clipboard()->setText(chem::smiles(copy)); });
        copyAs->addAction("InChI", this, [copy] { QApplication::clipboard()->setText(chem::info(copy).inchi); });
        copyAs->addAction("InChIKey", this, [copy] { QApplication::clipboard()->setText(chem::info(copy).inchiKey); });
        copyAs->addAction("MOL Block", this, [copy] { QApplication::clipboard()->setText(chem::toMolBlock(copy)); });
        copyAs->addAction("Image (PNG + SVG)", this, [this, ids] {
            QApplication::clipboard()->setMimeData(io::mimeData(io::subset(doc_, ids), renderer_, overlay_));
            emit status("Copied as image.");
        });
        auto* toRx = menu.addMenu("Add to Reaction Builder");
        const QString smi = chem::smiles(*m);
        toRx->addAction("As Reactant", this, [this, smi] { emit addToReaction(smi, 0); });
        toRx->addAction("As Reagent (above the arrow)", this, [this, smi] { emit addToReaction(smi, 1); });
        toRx->addAction("As Product", this, [this, smi] { emit addToReaction(smi, 2); });
        menu.addSeparator();
        addArrange(&menu, ids);
        menu.addAction("Delete Structure", this, [this, ids] {
            edit("Delete", [&](Document& d) { for (const auto& id : ids) edits::remove(d, id); });
        });
    } else if (h.kind == Hit::BracketHit) {
        const QString bid = h.id;
        const Bracket* br = doc_.bracket(bid);
        menu.addAction(br && !br->label.isEmpty() ? QString("Charge (%1)…").arg(br->label) : QString("Charge Outside…"),
                       this, [this, bid] { editBracketLabel(bid, false); });
        menu.addAction(br && !br->sub.isEmpty() ? QString("Subscript (%1)…").arg(br->sub) : QString("Subscript…"), this,
                       [this, bid] { editBracketLabel(bid, true); });
        auto* km = menu.addMenu("Shape");
        const QList<QPair<QString, QString>> kinds = {{"Square", "square"}, {"Round", "round"}, {"Curly", "curly"}};
        for (const auto& entry : kinds) {
            const QString label = entry.first, kind = entry.second;
            QAction* act = km->addAction(label, this, [this, bid, kind] {
                edit("Bracket shape", [&](Document& d) { if (Bracket* x = d.bracket(bid)) x->kind = kind; });
            });
            act->setCheckable(true);
            act->setChecked(br && br->kind == kind);
        }
        const QString curColor = br ? br->color : QString();
        menu.addAction("Colour…", this, [this, bid, curColor] {
            QColor c = QColorDialog::getColor(curColor.isEmpty() ? style_.color : QColor::fromString(curColor), this,
                                              "Bracket colour");
            if (c.isValid()) edit("Bracket colour", [&](Document& d) { if (Bracket* x = d.bracket(bid)) x->color = c.name(); });
        });
        if (!curColor.isEmpty())
            menu.addAction("Default Colour", this, [this, bid] {
                edit("Bracket colour", [&](Document& d) { if (Bracket* x = d.bracket(bid)) x->color.clear(); });
            });
        menu.addSeparator();
        addArrange(&menu, {bid});
        menu.addSeparator();
        menu.addAction("Delete Brackets", this, [this, bid] { edit("Delete", [&](Document& d) { edits::remove(d, bid); }); });
    } else if (h.kind == Hit::PlusHit) {
        const QString pid = h.id;
        menu.addAction("Remove Plus Sign", this, [this, pid] { removePlus(pid); });
    } else if (h.kind == Hit::CurvedHit) {
        const QString cid = h.id;
        const CurvedArrow* c = doc_.curvedArrow(cid);
        QAction* full = menu.addAction("Electron Pair (Full Head)", this, [this, cid] {
            edit("Mechanism arrow head", [&](Document& d) { d.curvedArrow(cid)->half = false; });
        });
        full->setCheckable(true);
        full->setChecked(!c->half);
        QAction* half = menu.addAction("Single Electron (Fishhook)", this, [this, cid] {
            edit("Mechanism arrow head", [&](Document& d) { d.curvedArrow(cid)->half = true; });
        });
        half->setCheckable(true);
        half->setChecked(c->half);
        menu.addSeparator();
        menu.addAction("Curve the Other Way", this, [this, h, cursor] { runAction("flip", h, cursor); });
        if (c->manual || c->shaped)
            menu.addAction("Reset Shape", this, [this, cid] {
                edit("Reset shape", [&](Document& d) {
                    CurvedArrow* x = d.curvedArrow(cid);
                    x->manual = false;
                    x->shaped = false;
                    x->fromOff = x->toOff = x->c1 = x->c2 = QPointF();
                });
            });
        menu.addAction("Colour…", this, [this, cid] {
            const CurvedArrow* x = doc_.curvedArrow(cid);
            QColor col = QColorDialog::getColor(x->color.isEmpty() ? style_.mechanismColor() : QColor::fromString(x->color), this,
                                                "Mechanism arrow colour");
            if (col.isValid()) edit("Arrow colour", [&](Document& d) { d.curvedArrow(cid)->color = col.name(); });
        });
        if (!c->color.isEmpty())
            menu.addAction("Default Colour", this, [this, cid] { edit("Arrow colour", [&](Document& d) { d.curvedArrow(cid)->color.clear(); }); });
        menu.addSeparator();
        addArrange(&menu, transformTargets(h));
        menu.addSeparator();
        menu.addAction("Delete Arrow", this, [this, cid] { edit("Delete", [&](Document& d) { edits::remove(d, cid); }); });
    } else if (h.kind == Hit::ArrowHit) {
        const QString arrowId = h.id;
        const Arrow* a = doc_.arrow(arrowId);
        menu.addAction("Edit Conditions…", this, [this, arrowId] { editArrow(arrowId); });
        menu.addAction("Edit in Reaction Builder", this, [this, arrowId] {
            selected_ = {arrowId};
            update();
            emit editReaction(arrowId);
        });
        auto* km = menu.addMenu("Kind");
        const QStringList kinds = {"Forward", "Equilibrium", "Retrosynthesis", "Dashed", "Crossed (no reaction)", "Resonance"};
        for (int k = 0; k < kinds.size(); ++k) {
            QAction* act = km->addAction(kinds[k], this, [this, arrowId, k] {
                edit("Arrow kind", [&](Document& d) { d.arrow(arrowId)->kind = ArrowKind(k); });
            });
            act->setCheckable(true);
            act->setChecked(int(a->kind) == k);
        }
        menu.addAction("Colour…", this, [this, arrowId] {
            const Arrow* x = doc_.arrow(arrowId);
            QColor c = QColorDialog::getColor(x->color.isEmpty() ? style_.arrowColor : QColor::fromString(x->color), this, "Arrow colour");
            if (c.isValid()) edit("Arrow colour", [&](Document& d) { d.arrow(arrowId)->color = c.name(); });
        });
        if (!a->color.isEmpty())
            menu.addAction("Default Colour", this, [this, arrowId] { edit("Arrow colour", [&](Document& d) { d.arrow(arrowId)->color.clear(); }); });
        if (doc_.stepLetters) {
            QAction* letter = menu.addAction("Show Step Letter", this, [this, arrowId] {
                edit("Step letter", [&](Document& d) { d.arrow(arrowId)->hideLetter = !d.arrow(arrowId)->hideLetter; });
            });
            letter->setCheckable(true);
            letter->setChecked(!a->hideLetter);
        }
        for (const auto& s : doc_.schemes)
            for (const auto& st : s.steps)
                if (st.arrow == arrowId && !st.noPlus.isEmpty())
                    menu.addAction("Restore Plus Signs", this, [this, arrowId] {
                        edit("Restore plus signs", [&](Document& d) {
                            for (auto& s2 : d.schemes) for (auto& st2 : s2.steps) if (st2.arrow == arrowId) st2.noPlus.clear();
                        });
                    });
        menu.addAction("Swap Above / Below Text", this, [this, arrowId] {
            edit("Swap arrow text", [&](Document& d) { Arrow* x = d.arrow(arrowId); std::swap(x->above, x->below); });
        });
        if (!a->above.isEmpty() || !a->below.isEmpty()) {
            QAction* subs = menu.addAction("Automatic Subscripts", this, [this, arrowId] {
                edit("Automatic subscripts", [&](Document& d) { Arrow* x = d.arrow(arrowId); x->plainText = !x->plainText; });
            });
            subs->setCheckable(true);
            subs->setChecked(!a->plainText);
            subs->setStatusTip("Off: the digits in this arrow's text stay as typed, for names such as CYP3A4");
        }
        QAction* diff = menu.addAction("Show Bond Changes", this, [this, arrowId] { toggleBondChanges({arrowId}); });
        diff->setCheckable(true);
        diff->setChecked(showsBondChanges(arrowId));
        menu.addAction("Reverse Direction", this, [this, arrowId] {
            edit("Reverse arrow", [&](Document& d) {
                Arrow* x = d.arrow(arrowId);
                std::swap(x->x1, x->x2);
                std::swap(x->y1, x->y2);
                std::reverse(x->via.begin(), x->via.end());
            });
        });

        auto* hm = menu.addMenu("Head");
        const QList<QPair<QString, QString>> heads = {{"Style Default", ""}, {"Filled", "filled"}, {"Open", "open"},
                                                      {"Half (Harpoon)", "half"}, {"None", "none"}};
        for (const auto& entry : heads) {
            const QString label = entry.first, key = entry.second;  // plain copies: lambdas capture them (older Apple clang can't capture bindings)
            QAction* act = hm->addAction(label, this, [this, arrowId, key] { edit("Arrow head", [&](Document& d) { d.arrow(arrowId)->headStyle = key; }); });
            act->setCheckable(true);
            act->setChecked(a->headStyle == key);
        }
        hm->addSeparator();
        QAction* both = hm->addAction("Both Ends", this, [this, arrowId] {
            edit("Arrow head", [&](Document& d) { d.arrow(arrowId)->bothHeads = !d.arrow(arrowId)->bothHeads; });
        });
        both->setCheckable(true);
        both->setChecked(a->bothHeads);

        auto* lm = menu.addMenu("Line");
        const QList<QPair<QString, QString>> lines = {{"Solid", ""}, {"Dashed", "dashed"}, {"Dotted", "dotted"}};
        for (const auto& entry : lines) {
            const QString label = entry.first, key = entry.second;
            QAction* act = lm->addAction(label, this, [this, arrowId, key] { edit("Arrow line", [&](Document& d) { d.arrow(arrowId)->line = key; }); });
            act->setCheckable(true);
            act->setChecked(a->line == key);
        }
        lm->addSeparator();
        const QList<QPair<QString, double>> weights = {{"Thin", 0.6}, {"Normal", 1.0}, {"Thick", 1.8}};
        for (const auto& entry : weights) {
            const QString label = entry.first;
            const double w = entry.second;
            QAction* act = lm->addAction(label, this, [this, arrowId, w] { edit("Arrow weight", [&](Document& d) { d.arrow(arrowId)->widthScale = w; }); });
            act->setCheckable(true);
            act->setChecked(std::abs(a->widthScale - w) < 1e-6);
        }

        // Corners: add one where you clicked, or remove the one under the cursor.
        {
            auto path = a->path();
            int nearCorner = -1;
            for (size_t i = 1; i + 1 < path.size(); ++i)
                if (len(path[i] - cursor) < 0.4) nearCorner = int(i) - 1;
            if (nearCorner >= 0) {
                menu.addAction("Remove This Corner", this, [this, arrowId, nearCorner] {
                    edit("Remove corner", [&](Document& d) { auto& v = d.arrow(arrowId)->via; v.erase(v.begin() + nearCorner); });
                });
            } else {
                int seg = 0;
                double best = 1e9;
                for (size_t i = 0; i + 1 < path.size(); ++i) {
                    double dd = distToSegment(cursor, path[i], path[i + 1]);
                    if (dd < best) { best = dd; seg = int(i); }
                }
                // The corner sits on the line, at the point nearest the click; drag it to bend.
                QPointF s0 = path[seg], s1 = path[seg + 1], sv = s1 - s0;
                double t = std::clamp(dot(cursor - s0, sv) / std::max(dot(sv, sv), 1e-9), 0.05, 0.95);
                QPointF corner = s0 + sv * t;
                menu.addAction("Add Corner Here", this, [this, arrowId, seg, corner] {
                    edit("Add corner", [&](Document& d) { auto& v = d.arrow(arrowId)->via; v.insert(v.begin() + seg, corner); });
                });
            }
        }
        if (!a->via.empty())
            menu.addAction("Straighten (Remove Corners)", this, [this, arrowId] { edit("Straighten arrow", [&](Document& d) { d.arrow(arrowId)->via.clear(); }); });
        menu.addSeparator();
        addTransforms(&menu, transformTargets(h));
        menu.addSeparator();
        addArrange(&menu, transformTargets(h));
        menu.addSeparator();
        menu.addAction("Delete Arrow", this, [this, arrowId] { edit("Delete", [&](Document& d) { edits::remove(d, arrowId); }); });
    } else if (h.kind == Hit::TextHit || h.kind == Hit::NumberHit) {
        const QString id = h.id;
        if (h.kind == Hit::TextHit) {
            const TextBox* tb = nullptr;
            for (const auto& t : doc_.texts) if (t.id == id) tb = &t;
            const QString text = tb ? tb->text : QString();
            menu.addAction("Edit Text…", this, [this, id] { editText(id); });
            // Bold and italic wrap each line in markup (**bold**, *italic*), so they mix with styling typed by hand.
            const bool bold = textlines::allBold(text), italic = textlines::allItalic(text);
            QAction* b = menu.addAction("Bold", this, [this, id, bold, italic] {
                edit("Bold", [&](Document& d) { d.text(id)->text = textlines::restyle(d.text(id)->text, !bold, italic); });
            });
            b->setCheckable(true);
            b->setChecked(bold);
            QAction* it = menu.addAction("Italic", this, [this, id, bold, italic] {
                edit("Italic", [&](Document& d) { d.text(id)->text = textlines::restyle(d.text(id)->text, bold, !italic); });
            });
            it->setCheckable(true);
            it->setChecked(italic);
            auto* sm = menu.addMenu("Size");
            const QList<double> sizes = {0, 7, 8, 9, 10, 12, 14, 18, 24, 36};
            for (double sz : sizes) {
                QAction* act = sm->addAction(sz == 0 ? QString("Style Default") : QString("%1 pt").arg(sz), this, [this, id, sz] {
                    edit("Text size", [&](Document& d) { d.text(id)->size = sz; });
                });
                act->setCheckable(true);
                act->setChecked(tb && std::abs(tb->size - sz) < 1e-6);
            }
            auto* al = menu.addMenu("Align");
            const QList<QPair<QString, QString>> aligns = {{"Left", ""}, {"Centre", "center"}, {"Right", "right"}};
            for (const auto& entry : aligns) {
                const QString label = entry.first, key = entry.second;
                QAction* act = al->addAction(label, this, [this, id, key] { edit("Align text", [&](Document& d) { d.text(id)->align = key; }); });
                act->setCheckable(true);
                act->setChecked(tb && tb->align == key);
            }
            const QString curColor = tb ? tb->color : QString();
            menu.addAction("Colour…", this, [this, id, curColor] {
                QColor c = QColorDialog::getColor(curColor.isEmpty() ? style_.textColor : QColor::fromString(curColor), this, "Text colour");
                if (c.isValid()) edit("Text colour", [&](Document& d) { d.text(id)->color = c.name(); });
            });
            if (!curColor.isEmpty())
                menu.addAction("Default Colour", this, [this, id] { edit("Text colour", [&](Document& d) { d.text(id)->color.clear(); }); });
            menu.addSeparator();
            addArrange(&menu, transformTargets(h));
            menu.addSeparator();
            menu.addAction("Delete Text", this, [this, id] { edit("Delete", [&](Document& d) { edits::remove(d, id); }); });
        } else {
            menu.addAction("Compound Name / Number…", this, [this, id] { editCompound(id); });
        }
    } else {
        menu.addAction("Paste", this, &Canvas::paste);
        menu.addAction("Select All", this, &Canvas::selectAll);
        if (!selected_.isEmpty()) {
            menu.addSeparator();
            QSet<QString> ids;
            for (const auto& id : selected_) {
                if (const Molecule* m = doc_.moleculeOfAtom(id)) ids.insert(m->id);
                else ids.insert(id);
            }
            auto* sel = menu.addMenu("Selection");
            addTransforms(sel, ids);
            sel->addSeparator();
            addArrange(sel, ids);
        }
        if (!doc_.empty()) {
            menu.addSeparator();
            menu.addAction("Arrange Scheme", this, &Canvas::arrangeScheme);
            menu.addAction("Number Compounds", this, &Canvas::numberCompounds);
        }
        menu.addSeparator();
        auto* tm = menu.addMenu("Insert Template");
        for (const auto& group : templates::all()) {
            auto* sub = tm->addMenu(group.name);
            for (const auto& t : group.items) {
                QString smi = t.smiles;
                sub->addAction(t.name, this, [this, smi, cursor] { insertSmiles(smi, cursor); });
            }
        }
        menu.addAction("Insert SMILES / InChI Here…", this, [this, cursor] {
            bool ok = false;
            QString text = QInputDialog::getMultiLineText(this, "Insert structure", "SMILES, InChI or MOL block:", {}, &ok);
            if (!ok || text.trimmed().isEmpty()) return;
            QString err;
            auto mols = chem::fromText(text, &err);
            if (mols.empty()) emit status("Could not read that structure. " + err);
            else insertMolecules(mols, cursor);
        });
        menu.addAction("Add Text Here…", this, [this, cursor] { addTextAt(cursor); });
        if (!doc_.empty())
            menu.addAction(selected_.isEmpty() ? "Brackets Around Everything" : "Brackets Around Selection", this,
                           [this] { addBracketsAroundSelection(); });
        menu.addSeparator();
        auto* styleMenu = menu.addMenu("Style");
        QStringList names = styles::availableNames();
        if (!names.contains(doc_.styleName)) names << doc_.styleName;
        for (const auto& n : names) {
            QAction* act = styleMenu->addAction(n, this, [this, n] { setStyleName(n); });
            act->setCheckable(true);
            act->setChecked(n == doc_.styleName);
        }
        QAction* grid = menu.addAction("Show Grid", this, [this] { setGrid(!showGrid_, snapGrid_, gridSize_); emit gridChanged(); });
        grid->setCheckable(true);
        grid->setChecked(showGrid_);
        QAction* snap = menu.addAction("Snap to Grid", this, [this] { setGrid(showGrid_, !snapGrid_, gridSize_); emit gridChanged(); });
        snap->setCheckable(true);
        snap->setChecked(snapGrid_);
        menu.addSeparator();
        menu.addAction("Zoom to Fit", this, &Canvas::zoomToFit);
        menu.addAction("Actual Size", this, &Canvas::resetZoom);
    }
    menu.exec(mapToGlobal(screen.toPoint()));
}

bool Canvas::arrowEndAt(QPointF screen, QString* arrowId, bool* head) const {
    const double tol = 9.0;  // screen pixels
    double best = tol;
    for (const auto& a : doc_.arrows) {
        ArrowGeom g = renderer_.arrowGeom(a, &doc_);
        double dh = len(toScreen(g.head) - screen), dt = len(toScreen(g.tail) - screen);
        if (dh < best) { best = dh; *arrowId = a.id; *head = true; }
        if (dt < best) { best = dt; *arrowId = a.id; *head = false; }
    }
    return best < tol;
}

int Canvas::bracketCornerAt(QPointF screen, QString* id) const {
    const double tol = 9.0;  // screen pixels
    double best = tol;
    int which = -1;
    for (const auto& b : doc_.brackets) {
        if (b.id != hover().id && !selected_.contains(b.id)) continue;
        const QRectF box = renderer_.bracketGeom(b).box;
        const QPointF corners[] = {box.topLeft(), box.topRight(), box.bottomRight(), box.bottomLeft()};
        for (int i = 0; i < 4; ++i) {
            const double d = len(toScreen(corners[i]) - screen);
            if (d < best) { best = d; which = i; *id = b.id; }
        }
    }
    return which;
}

void Canvas::editBracketLabel(const QString& id, bool subscript) {
    const Bracket* b = doc_.bracket(id);
    if (!b) return;
    bool ok = false;
    const QString cur = subscript ? b->sub : b->label;
    const QString text = QInputDialog::getText(
        this, subscript ? "Subscript" : "Charge",
        subscript ? "Subscript past the right bracket, e.g. n:" : "Superscript past the right bracket, e.g. 2- :",
        QLineEdit::Normal, cur, &ok);
    if (!ok) return;
    edit(subscript ? "Bracket subscript" : "Bracket charge", [&](Document& d) {
        if (Bracket* x = d.bracket(id)) {
            if (subscript) x->sub = text.trimmed();
            else x->label = text.trimmed();
        }
    });
}

QString Canvas::addBracketsAroundSelection() {
    // What to enclose: the selection, else everything drawn.
    QSet<QString> ids = actionTargets();
    if (ids.isEmpty()) {
        for (const auto& m : doc_.molecules) ids.insert(m.id);
        for (const auto& a : doc_.arrows) ids.insert(a.id);
        for (const auto& t : doc_.texts) ids.insert(t.id);
    }
    QRectF box;
    for (const auto& id : ids) {
        if (doc_.bracket(id)) continue;  // don't bracket the brackets
        QString obj = id;
        if (const Molecule* m = doc_.moleculeOfAtom(id)) obj = m->id;
        else if (const Molecule* m = doc_.moleculeOfBond(id)) obj = m->id;
        box |= objectRect(obj);
    }
    if (box.isNull() || box.width() <= 0) {
        emit status("Nothing to put brackets around: draw or select something first.");
        return {};
    }
    // Room to breathe: a quarter of a bond around what they enclose.
    const double pad = style_.bondLength * 0.25;
    const QRectF model(renderer_.toModel(box.topLeft() - QPointF(pad, pad)),
                       renderer_.toModel(box.bottomRight() + QPointF(pad, pad)));
    QString id;
    edit("Add brackets", [&](Document& d) { id = edits::addBracket(d, model); });
    if (!id.isEmpty()) {
        selected_ = {id};
        update();
        emit infoTargetChanged();
        emit status("Brackets added — Enter (or double-click) writes the charge outside them; drag a corner to resize.");
    }
    return id;
}

QStringList Canvas::commandIds() {
    return {"structure.flipH", "structure.flipV", "structure.rotateCW", "structure.rotateCCW", "structure.rotate180",
            "structure.align", "structure.toggleStereo", "structure.toggleCarbons", "structure.expandLabels",
            "structure.collapseLabels", "copy.smiles", "copy.inchi", "copy.inchikey", "copy.mol", "copy.image",
            "arrow.swapText", "arrow.plainText", "arrow.reverse", "arrow.straighten", "arrow.nextHead", "arrow.nextLine",
            "arrow.bothHeads",
            "arrow.toggleDiff", "reaction.continueRight", "reaction.continueLeft", "reaction.continueUp", "reaction.continueDown"};
}

void Canvas::setGrid(bool show, bool snap, double size) {
    showGrid_ = show;
    snapGrid_ = snap;
    gridSize_ = std::clamp(size, 0.05, 5.0);
    update();
}

QPointF Canvas::snapToGrid(QPointF model) const {
    return {std::round(model.x() / gridSize_) * gridSize_, std::round(model.y() / gridSize_) * gridSize_};
}

QSet<QString> Canvas::actionTargets() const {
    Hit h = mouseInside_ ? hover() : Hit{};
    if (h.kind != Hit::None && h.kind != Hit::NumberHit) return transformTargets(h);
    QSet<QString> ids;
    for (const auto& s : selected_) {
        if (const Molecule* m = doc_.moleculeOfAtom(s)) ids.insert(m->id);
        else ids.insert(s);
    }
    return ids;
}

void Canvas::duplicateSelection() {
    const QSet<QString> ids = actionTargets();
    if (ids.isEmpty()) { emit status("Hover over or select something to duplicate."); return; }
    QSet<QString> copies;
    edit("Duplicate", [&](Document& d) { copies = edits::duplicate(d, ids, QPointF(1.0, 1.0)); });
    selected_ = copies;
    update();
    emit infoTargetChanged();
}

void Canvas::restackSelection(bool toFront) {
    const QSet<QString> ids = actionTargets();
    if (ids.isEmpty()) { emit status("Hover over or select something first."); return; }
    edit(toFront ? "Bring to front" : "Send to back", [&](Document& d) { edits::restack(d, ids, toFront); });
}

void Canvas::continueReaction(QPointF dir) {
    // The selected structures (or the hovered one): a whole molecule counts if any part is selected.
    QStringList mols;
    auto addMol = [&](const Molecule* m) { if (m && !mols.contains(m->id)) mols << m->id; };
    for (const auto& s : selected_) {
        if (const Molecule* m = doc_.molecule(s)) addMol(m);
        else if (const Molecule* m = doc_.moleculeOfAtom(s)) addMol(m);
        else addMol(doc_.moleculeOfBond(s));
    }
    if (mols.isEmpty() && mouseInside_ && !hover().molId.isEmpty()) addMol(doc_.molecule(hover().molId));
    if (mols.isEmpty()) { emit status("Select a structure first, then Ctrl+arrow key continues the reaction from it."); return; }

    // Lay out in points, like Arrange Scheme: structure, gap, arrow, gap, copy.
    QRectF body, withNames;
    for (const auto& id : mols) {
        const Molecule* m = doc_.molecule(id);
        QRectF r = renderer_.moleculeRect(*m, overlay_);
        body = body.isNull() ? r : body.united(r);
        QRectF n = renderer_.numberRect(*m, overlay_);
        r = n.isNull() ? r : r.united(n);
        withNames = withNames.isNull() ? r : withNames.united(r);
    }
    const double gap = style_.schemeSpacing, L = style_.arrowMinLength;
    const bool horizontal = std::abs(dir.x()) > 0.5;
    // The arrow leaves from the edge it points out of (below the names when going down).
    const QRectF& from = dir.y() > 0.5 ? withNames : body;
    QPointF edge = horizontal ? QPointF(dir.x() > 0 ? from.right() : from.left(), body.center().y())
                              : QPointF(body.center().x(), dir.y() > 0 ? from.bottom() : from.top());
    QPointF tail = edge + dir * gap, head = tail + dir * L;
    // The copy's near side sits one gap past the head.
    double nearSide = horizontal ? (dir.x() > 0 ? body.left() : body.right()) : (dir.y() > 0 ? body.top() : body.bottom());
    double target = horizontal ? head.x() + dir.x() * gap : head.y() + dir.y() * gap;
    QPointF delta = horizontal ? QPointF(target - nearSide, 0) : QPointF(0, target - nearSide);

    QStringList copies;
    edit("Continue reaction", [&](Document& d) {
        copies = edits::continueReaction(d, mols, renderer_.toModel(tail), renderer_.toModel(head), renderer_.toModel(delta));
    });
    // Select the copy so the next Ctrl+arrow carries on from it.
    selected_.clear();
    for (const auto& c : copies) selected_.insert(c);
    update();
    emit infoTargetChanged();
}

void Canvas::moveFocus(QPointF dir) {
    // To the bonded neighbour that lies most nearly in that direction (within about 70°).
    const Molecule* m = doc_.moleculeOfAtom(stickyAtom_);
    if (!m) return;
    QPointF here = m->atom(stickyAtom_)->pos();
    QString best;
    double bestDot = 0.35;
    for (const auto& nb : m->neighbors(stickyAtom_)) {
        double dd = dot(unit(m->atom(nb)->pos() - here), dir);
        if (dd > bestDot) { bestDot = dd; best = nb; }
    }
    if (best.isEmpty()) return;
    stickyAtom_ = best;
    updateHover(lastMouse_);
    update();
}

bool Canvas::showsBondChanges(const QString& arrowId) const {
    for (const auto& s : doc_.schemes)
        for (const auto& st : s.steps)
            if (st.arrow == arrowId) return st.showDiff;
    return false;
}

void Canvas::toggleBondChanges(QStringList arrowIds) {
    // No arrows given: every step.
    Document probe = doc_;
    edits::buildScheme(probe);
    if (arrowIds.isEmpty())
        for (const auto& s : probe.schemes) for (const auto& st : s.steps) arrowIds << st.arrow;
    bool anyStep = false, turnOn = false;
    for (const auto& s : probe.schemes)
        for (const auto& st : s.steps)
            if (arrowIds.contains(st.arrow)) { anyStep = true; turnOn |= !st.showDiff; }
    if (!anyStep) {
        emit status("That arrow has no reactant and product to compare: draw them behind its tail and past its head.");
        return;
    }
    edit(turnOn ? "Show bond changes" : "Hide bond changes", [&](Document& d) {
        edits::buildScheme(d);
        for (auto& s : d.schemes)
            for (auto& st : s.steps) {
                if (!arrowIds.contains(st.arrow)) continue;
                st.showDiff = turnOn;
                if (!turnOn || st.manualMap) continue;
                // Colouring needs a mapping: map the step automatically if none of its atoms are.
                bool mapped = false;
                for (const auto& id : st.reactants + st.products)
                    if (const Molecule* m = d.molecule(id))
                        for (const auto& a : m->atoms) mapped |= a.map != 0;
                if (mapped) continue;
                std::vector<Molecule*> rs, ps;
                for (const auto& id : st.reactants) if (Molecule* m = d.molecule(id)) rs.push_back(m);
                for (const auto& id : st.products) if (Molecule* m = d.molecule(id)) ps.push_back(m);
                if (!rs.empty() && !ps.empty()) chem::autoMap(rs, ps);
            }
    });
    emit status(turnOn ? "Bonds broken, formed and changed are coloured (Reaction → Arrow → Show Bond Changes to hide)."
                       : "Bond changes hidden.");
}

void Canvas::command(const QString& id) {
    static const QHash<QString, QPointF> continueDirs = {{"reaction.continueRight", {1, 0}}, {"reaction.continueLeft", {-1, 0}},
                                                         {"reaction.continueUp", {0, -1}}, {"reaction.continueDown", {0, 1}}};
    if (continueDirs.contains(id)) { continueReaction(continueDirs[id]); return; }
    // Acts on what's under the cursor (with the selection, if that's part of it), else on the selection.
    Hit h = mouseInside_ ? hover() : Hit{};
    QSet<QString> ids;
    if (h.kind != Hit::None && h.kind != Hit::NumberHit) ids = transformTargets(h);
    else if (h.kind == Hit::NumberHit) ids = {h.id};
    else
        for (const auto& s : selected_) {
            if (const Molecule* m = doc_.moleculeOfAtom(s)) ids.insert(m->id);
            else ids.insert(s);
        }
    QStringList mols, arrows;
    for (const auto& x : ids) {
        if (doc_.molecule(x)) mols << x;
        else if (doc_.arrow(x)) arrows << x;
    }
    auto need = [&](bool ok, const char* what) {
        if (!ok) emit status(QString("Hover over or select %1 first.").arg(what));
        return ok;
    };

    if (id == "arrow.toggleDiff") { toggleBondChanges(arrows); return; }

    struct T { const char* id; double a, b, c, d; };
    static const T transforms[] = {{"structure.flipH", -1, 0, 0, 1}, {"structure.flipV", 1, 0, 0, -1},
                                   {"structure.rotateCW", 0, -1, 1, 0}, {"structure.rotateCCW", 0, 1, -1, 0},
                                   {"structure.rotate180", -1, 0, 0, -1}};
    for (const auto& t : transforms)
        if (id == t.id) {
            if (!need(!ids.isEmpty(), "something")) return;
            edit("Transform", [&](Document& d) { edits::transformObjects(d, ids, t.a, t.b, t.c, t.d); });
            return;
        }

    if (id == "structure.align") {
        if (!need(mols.size() == 1, "one structure")) return;
        QString ref = alignReference(mols.front());
        if (ref.isEmpty()) emit status("No reactant or product to line up with: draw an arrow to it first.");
        else alignToNeighbour(mols.front(), ref);
        return;
    }
    if (id == "structure.toggleStereo" || id == "structure.toggleCarbons") {
        if (!need(!mols.isEmpty(), "a structure")) return;
        bool Molecule::*flag = id == "structure.toggleStereo" ? &Molecule::showStereo : &Molecule::showCarbons;
        bool on = !(doc_.molecule(mols.front())->*flag);
        edit(id == "structure.toggleStereo" ? "Stereo labels" : "All carbons", [&](Document& d) {
            for (const auto& m : mols) d.molecule(m)->*flag = on;
        });
        return;
    }
    if (id == "structure.expandLabels" || id == "structure.collapseLabels") {
        if (!need(!mols.isEmpty(), "a structure")) return;
        const bool expand = id == "structure.expandLabels";
        // A hovered label atom (or a hovered expanded group) does just that one; otherwise all of them.
        QString only = h.kind == Hit::AtomHit ? h.id : QString();
        edit(expand ? "Expand labels" : "Collapse labels", [&](Document& d) {
            for (const auto& mid : mols) {
                Molecule* m = d.molecule(mid);
                if (!m) continue;
                if (expand) {
                    QStringList atoms;
                    for (const auto& a : m->atoms)
                        if (chem::canExpand(a) && (only.isEmpty() || a.id == only)) atoms << a.id;
                    for (const auto& a : atoms) chem::expandLabel(d, a);
                } else {
                    QStringList anchors;
                    for (const auto& g : m->groups)
                        if (only.isEmpty() || g.atoms.contains(only)) anchors << g.anchor;
                    for (const auto& a : anchors) if (d.molecule(mid)) edits::contractGroup(d, mid, a);
                }
            }
        });
        return;
    }
    if (id.startsWith("copy.")) {
        if (!need(!mols.isEmpty(), "a structure")) return;
        if (id == "copy.image") {
            QApplication::clipboard()->setMimeData(io::mimeData(io::subset(doc_, ids), renderer_, overlay_));
        } else {
            QStringList out;
            for (const auto& mid : mols) {
                const Molecule& m = *doc_.molecule(mid);
                if (id == "copy.smiles") out << chem::smiles(m);
                else if (id == "copy.inchi") out << chem::info(m).inchi;
                else if (id == "copy.inchikey") out << chem::info(m).inchiKey;
                else out << chem::toMolBlock(m);
            }
            QApplication::clipboard()->setText(out.join(id == "copy.mol" ? "$$$$\n" : "\n"));
        }
        emit status(QString("Copied %1 structure%2.").arg(mols.size()).arg(mols.size() == 1 ? "" : "s"));
        return;
    }
    if (id.startsWith("arrow.")) {
        if (!need(!arrows.isEmpty(), "an arrow")) return;
        static const QStringList heads = {"", "filled", "open", "half", "none"};
        static const QStringList lines = {"", "dashed", "dotted"};
        edit("Arrow", [&](Document& d) {
            for (const auto& aid : arrows) {
                Arrow* a = d.arrow(aid);
                if (id == "arrow.swapText") std::swap(a->above, a->below);
                else if (id == "arrow.plainText") a->plainText = !a->plainText;
                else if (id == "arrow.reverse") {
                    std::swap(a->x1, a->x2);
                    std::swap(a->y1, a->y2);
                    std::reverse(a->via.begin(), a->via.end());
                } else if (id == "arrow.straighten") a->via.clear();
                else if (id == "arrow.nextHead") a->headStyle = heads[(heads.indexOf(a->headStyle) + 1) % heads.size()];
                else if (id == "arrow.nextLine") a->line = lines[(lines.indexOf(a->line) + 1) % lines.size()];
                else if (id == "arrow.bothHeads") a->bothHeads = !a->bothHeads;
            }
        });
        return;
    }
}

void Canvas::setTool(Tool t) {
    if (tool_ == t) return;
    tool_ = t;
    bentPts_.clear();
    curvedPending_ = false;
    rotateIds_.clear();
    preview_.clear();
    drag_ = Drag::None;
    if (t == Tool::Select) unsetCursor();
    else setCursor(t == Tool::Text ? Qt::IBeamCursor : Qt::CrossCursor);
    updateStatus();
    update();
    emit toolChanged(int(t));
}

QPointF Canvas::bentSnap(QPointF model, bool snap) const {
    if (!snap || bentPts_.empty()) return model;
    // Each new corner continues horizontally or vertically from the last one.
    QPointF prev = bentPts_.back(), v = model - prev;
    return std::abs(v.x()) >= std::abs(v.y()) ? QPointF(model.x(), prev.y()) : QPointF(prev.x(), model.y());
}

void Canvas::finishBentArrow() {
    std::vector<QPointF> pts;
    for (const auto& p : bentPts_)
        if (pts.empty() || len(p - pts.back()) > 0.2) pts.push_back(p);  // a double-click repeats its point
    bentPts_.clear();
    preview_.clear();
    update();
    if (pts.size() < 2) return;
    edit("Add bent arrow", [&](Document& d) {
        QString id = edits::addArrow(d, pts.front(), 3.0);
        Arrow* a = d.arrow(id);
        a->x2 = pts.back().x();
        a->y2 = pts.back().y();
        a->via.assign(pts.begin() + 1, pts.end() - 1);
    });
}

void Canvas::addTextAt(QPointF model) {
    bool ok = false;
    QString t = QInputDialog::getMultiLineText(this, "Add text", "Text (**bold**, *italic*):", {}, &ok);
    if (ok && !t.trimmed().isEmpty()) edit("Add text", [&](Document& d) { edits::addText(d, model, t); });
}

void Canvas::setMapMode(bool on) {
    if (mapMode_ == on) return;
    mapMode_ = on;
    drag_ = Drag::None;
    preview_.clear();
    setCursor(on ? Qt::CrossCursor : Qt::ArrowCursor);
    if (!on) unsetCursor();
    updateStatus();
    update();
    emit mapModeChanged(on);
}

void Canvas::finishMapLink(QPointF screen) {
    const QString from = pressHit_.id;
    auto hits = hitTest(screen);
    auto target = std::find_if(hits.begin(), hits.end(),
                               [&](const Hit& x) { return x.kind == Hit::AtomHit && x.id != from; });
    if (target == hits.end()) {
        // Dropped on empty canvas: unmap.
        if (!mapping::stepOfAtom(doc_, from)) {
            emit status("That atom isn't part of a reaction step.");
            return;
        }
        edit("Unmap atom", [&](Document& d) {
            if (Step* st = mapping::stepOfAtom(d, from)) mapping::unlink(d, *st, from);
        });
        return;
    }
    const QString to = target->id;
    QString r, p;
    if (!mapping::stepLinking(doc_, from, to, &r, &p)) {
        emit status("Map a reactant atom to a product atom of the same reaction step.");
        return;
    }
    const Atom* ra = doc_.moleculeOfAtom(r)->atom(r);
    const Atom* pa = doc_.moleculeOfAtom(p)->atom(p);
    if (ra->el != pa->el) {
        emit status(QString("Can't map %1 to %2: atoms keep their element across a reaction.").arg(ra->el, pa->el));
        return;
    }
    edit("Map atoms", [&](Document& d) {
        QString rr, pp;
        if (Step* st = mapping::stepLinking(d, r, p, &rr, &pp)) mapping::link(d, *st, rr, pp);
    });
}

QString Canvas::selectedArrow() const {
    for (const auto& a : doc_.arrows) if (selected_.contains(a.id)) return a.id;
    for (const auto& s : doc_.schemes)
        for (const auto& st : s.steps)
            for (const auto& list : {st.reactants, st.agents, st.products})
                for (const auto& id : list)
                    if (selected_.contains(id)) return st.arrow;
    return {};
}

std::optional<ReactionSpec> Canvas::reactionFor(const QString& arrowId, bool withMaps) const {
    const Arrow* a = doc_.arrow(arrowId);
    if (!a) return std::nullopt;
    ReactionSpec spec;
    spec.above = a->above;
    spec.below = a->below;
    spec.kind = a->kind;
    spec.autoMap = !withMaps;
    for (const auto& s : doc_.schemes)
        for (const auto& st : s.steps) {
            if (st.arrow != arrowId) continue;
            auto text = [&](const QStringList& ids) {
                QStringList out;
                for (const auto& id : ids)
                    if (const Molecule* m = doc_.molecule(id)) out << (withMaps ? chem::smilesWithMaps(*m) : chem::smiles(*m));
                return out;
            };
            spec.reactants = text(st.reactants);
            spec.agents = text(st.agents);
            spec.products = text(st.products);
            spec.showDiff = st.showDiff;
        }
    return spec;
}

ReactionResult Canvas::applyReaction(const ReactionSpec& spec, const QString& arrowId, int mergeKey) {
    ReactionResult res;
    // Parse every row first; rows that fail are reported and left out.
    auto parse = [&](const QStringList& rows) {
        std::vector<Molecule> out;
        for (const auto& row : rows) {
            QString err;
            auto m = row.trimmed().isEmpty() ? std::nullopt : chem::fromSmilesOrSmarts(row, &err);
            res.errors << (row.trimmed().isEmpty() ? QString() : (m ? QString() : (err.isEmpty() ? "Invalid" : err)));
            if (m) out.push_back(*m);
        }
        return out;
    };
    auto rMols = parse(spec.reactants), aMols = parse(spec.agents), pMols = parse(spec.products);

    edit(arrowId.isEmpty() ? "New reaction" : "Edit reaction", [&](Document& d) {
        Arrow* arrow = arrowId.isEmpty() ? nullptr : d.arrow(arrowId);
        QPointF anchor;
        if (arrow) {
            anchor = arrow->tail();
            // Drop the old structures of this step unless another step still uses them.
            QStringList old;
            for (const auto& s : d.schemes)
                for (const auto& st : s.steps)
                    if (st.arrow == arrowId) old = st.reactants + st.agents + st.products;
            for (const auto& id : old) {
                bool shared = false;
                for (const auto& s : d.schemes)
                    for (const auto& st : s.steps)
                        if (st.arrow != arrowId &&
                            (st.reactants.contains(id) || st.agents.contains(id) || st.products.contains(id)))
                            shared = true;
                if (!shared) edits::remove(d, id);
            }
        } else {
            // New reactions go below everything else.
            QRectF b = renderer_.documentBounds(d, overlay_);
            anchor = b.isNull() ? QPointF(0, 0) : renderer_.toModel(QPointF(b.left(), b.bottom())) + QPointF(0, 4);
            res.arrowId = edits::addArrow(d, anchor, 3.0);
            arrow = d.arrow(res.arrowId);
        }
        if (res.arrowId.isEmpty()) res.arrowId = arrowId;
        arrow = d.arrow(res.arrowId);
        arrow->above = spec.above;
        arrow->below = spec.below;
        arrow->kind = spec.kind;

        Step* step = nullptr;
        for (auto& s : d.schemes)
            for (auto& st : s.steps)
                if (st.arrow == res.arrowId) step = &st;
        if (!step) {
            Scheme s;
            s.id = d.newId("s");
            s.steps.push_back(Step{});
            s.steps.back().arrow = res.arrowId;
            d.schemes.push_back(s);
            step = &d.schemes.back().steps.back();
        }
        step->reactants = edits::insertMolecules(d, rMols, anchor - QPointF(3, 0));
        step->agents = edits::insertMolecules(d, aMols, anchor + QPointF(1.5, -3));
        step->products = edits::insertMolecules(d, pMols, anchor + QPointF(6, 0));
        step->showDiff = spec.showDiff;
        step->manualMap = !spec.autoMap;

        std::vector<Molecule*> rs, ps;
        for (const auto& id : step->reactants) rs.push_back(d.molecule(id));
        for (const auto& id : step->products) ps.push_back(d.molecule(id));
        if (spec.autoMap && !rs.empty() && !ps.empty()) chem::autoMap(rs, ps);
        for (auto* m : ps)
            for (const auto& a : m->atoms) res.mapped += a.map > 0;

        // Lay out with chemistry for the new structures so label widths are right.
        ChemOverlay ov = overlay_;
        for (const auto& list : {step->reactants, step->agents, step->products})
            for (const auto& id : list) {
                auto an = chem::analyze(*d.molecule(id));
                for (auto it = an.implicitH.begin(); it != an.implicitH.end(); ++it) ov.implicitH[it.key()] = it.value();
                ov.aromaticRings[id] = an.aromaticRings;
            }
        edits::renumber(d);
        layout::layoutSchemes(d, renderer_, ov, nullptr, orthogonalArrange_);
    }, mergeKey);
    return res;
}

// ---------------------------------------------------------------------------
// Mechanism arrows, snap guides, align and rotate

Hit Canvas::curvedTargetAt(QPointF screen, QPointF model, QPointF* end) const {
    const auto hits = hitTest(screen);
    // An atom under the mouse wins over a bond (dropped beside an atom's centre, it means the atom).
    for (Hit::Kind want : {Hit::AtomHit, Hit::BondHit})
        for (const auto& x : hits) {
            if (x.kind != want) continue;
            if (drag_ == Drag::DrawCurved && x.id == pressHit_.id) continue;  // not back onto where it starts
            QPointF p;
            if (doc_.resolve(endFor(x, model), &p)) {
                if (end) *end = p;
                return x;
            }
        }
    // Nothing right under the mouse: the nearest atom or bond close by (within most of a bond length).
    Hit near;
    double best = 0.8;
    for (const auto& m : doc_.molecules) {
        for (const auto& a : m.atoms) {
            const double dd = len(a.pos() - model);
            if (dd < best && !(drag_ == Drag::DrawCurved && a.id == pressHit_.id)) { best = dd; near = {Hit::AtomHit, a.id, m.id, dd}; }
        }
        for (const auto& b : m.bonds) {
            const double dd = distToSegment(model, m.atom(b.a)->pos(), m.atom(b.b)->pos()) + 0.15;  // atoms win at bond ends
            if (dd < best && !(drag_ == Drag::DrawCurved && b.id == pressHit_.id)) { best = dd; near = {Hit::BondHit, b.id, m.id, dd}; }
        }
    }
    if (near.kind != Hit::None) {
        QPointF p;
        if (doc_.resolve(endFor(near, model), &p)) {
            if (end) *end = p;
            return near;
        }
    }
    if (end) *end = model;
    return {};
}

CurvedEnd Canvas::endFor(const Hit& h, QPointF model) const {
    CurvedEnd e;
    if (h.kind == Hit::AtomHit) {
        e.atom = h.id;
        if (const Molecule* m = doc_.moleculeOfAtom(h.id)) {
            const Atom* a = m->atom(h.id);
            // From an atom that shows lone pairs, the arrow starts at the one facing where it goes.
            e.lonePair = a->lonePairs > 0;
        }
    } else if (h.kind == Hit::BondHit) {
        e.bond = h.id;
    } else {
        e.x = model.x();
        e.y = model.y();
    }
    return e;
}

void Canvas::finishCurved(const Hit& h, QPointF model) {
    curvedPending_ = false;
    const CurvedEnd to = endFor(h, model);
    const CurvedEnd from = curvedFrom_;
    const bool half = curvedHalf_;
    if (!doc_.resolve(from, nullptr)) { update(); return; }
    if (to.attached() && to.atom == from.atom && to.bond == from.bond) {
        emit status("A mechanism arrow needs to go somewhere else: hover a different atom or bond.");
        update();
        return;
    }
    QString id;
    edit(half ? "Add fishhook arrow" : "Add mechanism arrow", [&](Document& d) { id = edits::addCurved(d, from, to, half); });
    if (!id.isEmpty()) emit status("Mechanism arrow added — drag it to reshape, drag an end to re-attach.");
    update();
}

void Canvas::removePlus(const QString& plusId) {
    // "plus:<arrow>:<structure it follows>"
    const QString arrow = plusId.section(':', 1, 1), after = plusId.section(':', 2);
    edit("Remove plus sign", [&](Document& d) {
        for (auto& s : d.schemes)
            for (auto& st : s.steps)
                if (st.arrow == arrow && !st.noPlus.contains(after)) st.noPlus << after;
    });
    updateHover(lastMouse_);
}

void Canvas::startCurved(bool half) {
    const QPointF cursor = mouseInside_ ? toModel(lastMouse_) : toModel(rect().center());
    runAction(half ? "curved:half" : "curved:full", mouseInside_ ? hover() : Hit{}, cursor);
}

int Canvas::curvedHandleAt(QPointF screen, QString* id) const {
    const double tol = 8.0;
    double best = tol;
    int which = -1;
    for (const auto& c : doc_.curved) {
        bool active = selected_.contains(c.id);
        for (const auto& h : hits_) active |= h.kind == Hit::CurvedHit && h.id == c.id;
        if (!active) continue;
        const CurvedGeom g = renderer_.curvedGeom(c, doc_, overlay_);
        if (!g.ok) continue;
        const QPointF pts[] = {g.start, g.tip, g.c1, g.c2};
        for (int k = 0; k < (g.isArc ? 2 : 4); ++k) {
            const double dd = len(toScreen(pts[k]) - screen);
            if (dd < best) { best = dd; *id = c.id; which = k; }
        }
    }
    return which;
}

CurvedArrow Canvas::withShape(const CurvedArrow& c, const Document& d) const {
    if (c.shaped) return c;
    CurvedArrow out = c;
    const CurvedGeom g = renderer_.curvedGeom(c, d, overlay_);
    if (!g.ok) return out;
    const double bl = style_.bondLength;
    QPointF c1 = g.c1, c2 = g.c2;
    if (g.isArc) {  // an arc: its end directions, a third of the way along
        const double third = len(g.tip - g.start) / 3;
        c1 = g.start + unit(g.apex - g.start) * third;
        c2 = g.tip + unit(g.apex - g.tip) * third;
    }
    out.shaped = true;
    out.fromOff = (g.start - g.anchorFrom) / bl;
    out.toOff = (g.tip - g.anchorTo) / bl;
    out.c1 = (c1 - g.start) / bl;
    out.c2 = (c2 - g.tip) / bl;
    return out;
}

QRectF Canvas::objectRect(const QString& id) const {
    if (const Molecule* m = doc_.molecule(id)) return renderer_.moleculeRect(*m, overlay_);
    if (const Molecule* m = doc_.moleculeOfAtom(id)) {
        QPointF c = renderer_.toPt(m->atom(id)->pos());
        return QRectF(c, QSizeF(0.01, 0.01));
    }
    if (const Molecule* m = doc_.moleculeOfBond(id)) {
        const Bond* b = m->bond(id);
        return QRectF(renderer_.toPt(m->atom(b->a)->pos()), renderer_.toPt(m->atom(b->b)->pos())).normalized();
    }
    if (const Arrow* a = doc_.arrow(id)) {
        QRectF r;
        for (const auto& q : renderer_.arrowGeom(*a, &doc_).path) r |= QRectF(q, QSizeF(0.01, 0.01));
        return r;
    }
    for (const auto& t : doc_.texts) if (t.id == id) return renderer_.textRect(t);
    if (const Bracket* b = doc_.bracket(id)) return renderer_.bracketGeom(*b).bounds;
    if (const CurvedArrow* c = doc_.curvedArrow(id))
        if (const CurvedGeom g = renderer_.curvedGeom(*c, doc_, overlay_); g.ok) return g.bounds;
    return {};
}

QPointF Canvas::snapGuideDelta(const QSet<QString>& ids, QPointF delta) {
    // The dragged things as one box, and every other object as a box to line up with.
    QSet<QString> movingMols;
    snap::Box moving;
    for (const auto& id : ids) {
        if (const Molecule* m = doc_.molecule(id)) movingMols.insert(m->id);
        else if (const Molecule* m = doc_.moleculeOfAtom(id)) movingMols.insert(m->id);
        else if (const Molecule* m = doc_.moleculeOfBond(id)) movingMols.insert(m->id);
        moving.rect |= objectRect(id);
    }
    if (moving.rect.isNull() && moving.rect.width() <= 0) return {};
    const QPointF dPt = renderer_.toPt(delta);
    moving.rect.translate(dPt);
    auto baseline = [&](const TextBox& t) {
        const FontSpec f = renderer_.textFont(t);
        return renderer_.textRect(t).top() + renderer_.capHeight(f) + f.size * 0.1;
    };
    for (const auto& t : doc_.texts) if (ids.contains(t.id)) moving.baselines.push_back(baseline(t) + dPt.y());

    std::vector<snap::Box> others;
    for (const auto& m : doc_.molecules)
        if (!movingMols.contains(m.id)) others.push_back({renderer_.moleculeRect(m, overlay_), {}});
    for (const auto& a : doc_.arrows) if (!ids.contains(a.id)) others.push_back({objectRect(a.id), {}});
    for (const auto& t : doc_.texts) if (!ids.contains(t.id)) others.push_back({renderer_.textRect(t), {baseline(t)}});

    const snap::Result r = snap::snapMove(moving, others, 6.0 / zoom_);
    guides_ = r.guides;
    return renderer_.toModel(r.delta);
}

void Canvas::alignSelection(snap::Align mode) { alignIds(actionTargets(), mode); }

void Canvas::alignIds(const QSet<QString>& in, snap::Align mode) {
    // Whole objects only: a selected atom stands for its structure.
    QStringList ids;
    for (const auto& id : in) {
        QString obj = id;
        if (const Molecule* m = doc_.moleculeOfAtom(id)) obj = m->id;
        else if (const Molecule* m = doc_.moleculeOfBond(id)) obj = m->id;
        if (doc_.curvedArrow(obj)) continue;  // they follow their structures
        if (!ids.contains(obj) && !objectRect(obj).isNull()) ids << obj;
    }
    const bool distribute = mode == snap::Align::DistributeH || mode == snap::Align::DistributeV;
    if (ids.size() < (distribute ? 3 : 2)) {
        emit status(distribute ? "Select three or more objects to distribute." : "Select two or more objects to align.");
        return;
    }
    std::vector<QRectF> rects;
    for (const auto& id : ids) rects.push_back(objectRect(id));
    const auto deltas = snap::alignDeltas(rects, mode);
    edit(distribute ? "Distribute" : "Align", [&](Document& d) {
        for (int i = 0; i < ids.size(); ++i) edits::moveObjects(d, {ids[i]}, renderer_.toModel(deltas[i]));
    });
}

void Canvas::startRotate() { startRotateOn(actionTargets()); }

void Canvas::startRotateOn(const QSet<QString>& in) {
    QSet<QString> ids;
    for (const auto& id : in) {
        if (const Molecule* m = doc_.moleculeOfAtom(id)) ids.insert(m->id);
        else if (const Molecule* m = doc_.moleculeOfBond(id)) ids.insert(m->id);
        else if (doc_.molecule(id) || doc_.arrow(id) || doc_.text(id)) ids.insert(id);
    }
    if (ids.isEmpty()) { emit status("Hover over or select a structure first, then press Shift+R to rotate it."); return; }
    rotateIds_ = ids;
    emit status("Drag the round handle to rotate (15° steps; Alt: freely) · Esc or a click elsewhere: done");
    update();
}

QPointF Canvas::rotateHandle() const {
    QRectF b;
    for (const auto& id : rotateIds_) b |= objectRect(id);
    // Above the objects; while turning, it goes round the centre with the mouse.
    const QPointF c = drag_ == Drag::Rotate ? renderer_.toPt(rotateCenter_) : b.center();
    const double reach = (drag_ == Drag::Rotate ? rotateReach_ : b.height() / 2) + 18 / zoom_;
    const double ang = (drag_ == Drag::Rotate ? rotateStart_ + rotateShown_ : -M_PI / 2);
    return renderer_.toModel(c + QPointF(std::cos(ang), std::sin(ang)) * reach);
}

void Canvas::silence(const Warning& w, const QString& scope) {
    if (scope == "instance") {
        edit("Silence warning", [&](Document& d) { d.suppressedInstances.insert(w.key()); });
    } else if (scope == "document") {
        edit("Silence " + w.code, [&](Document& d) { d.suppressedCodes.insert(w.code); });
    } else if (scope == "global") {
        globalSilenced_.insert(w.code);
        warnings::setGlobalSilenced(globalSilenced_);
        refreshWarnings();
        update();
    } else if (scope == "reload") {
        globalSilenced_ = warnings::globalSilenced();
        refreshWarnings();
        update();
    }
}

}  // namespace cd
