#include "render/Layout.h"

#include "core/model/Geometry.h"

#include <QHash>
#include <QMap>

#include <algorithm>
#include <cmath>

namespace cd::layout {

namespace {

using namespace geom;

// Everything here works in points.
struct Ctx {
    Document& d;
    const Renderer& r;
    const ChemOverlay& ov;
    const Style& s;
    double plusW;
};

// A structure's footprint: the drawing plus its name/number underneath.
QRectF box(const Ctx& c, const QString& id) {
    const Molecule& m = *c.d.molecule(id);
    QRectF b = c.r.moleculeRect(m, c.ov);
    QRectF n = c.r.numberRect(m, c.ov);
    return n.isNull() ? b : b | n;
}

// The point a structure is aligned by: horizontally its footprint's centre; vertically the centre of the
// drawing itself on horizontal arrows (so the arrow meets the structure mid-height), else the footprint's.
QPointF anchor(const Ctx& c, const QString& id, bool horizontal) {
    QRectF b = box(c, id);
    QRectF m = c.r.moleculeRect(*c.d.molecule(id), c.ov);
    return {b.center().x(), horizontal ? m.center().y() : b.center().y()};
}

// Distance from point p (inside rect) to the rect's edge along dir.
double extent(const QRectF& rect, QPointF p, QPointF dir) {
    double t = 1e9;
    if (dir.x() > 1e-9) t = std::min(t, (rect.right() - p.x()) / dir.x());
    if (dir.x() < -1e-9) t = std::min(t, (rect.left() - p.x()) / dir.x());
    if (dir.y() > 1e-9) t = std::min(t, (rect.bottom() - p.y()) / dir.y());
    if (dir.y() < -1e-9) t = std::min(t, (rect.top() - p.y()) / dir.y());
    return t > 1e8 ? 0 : t;
}

void moveTo(Ctx& c, const QString& id, bool horizontal, QPointF where) {
    QPointF delta = where - anchor(c, id, horizontal);
    c.d.molecule(id)->translate(delta / c.s.bondLength);
}

// Length a group of structures takes up along dir, including the gaps and plus signs between them.
double groupLength(const Ctx& c, const QStringList& ids, bool horizontal, QPointF dir) {
    double total = 0;
    for (int i = 0; i < ids.size(); ++i) {
        QRectF b = box(c, ids[i]);
        QPointF a = anchor(c, ids[i], horizontal);
        total += extent(b, a, dir) + extent(b, a, -dir);
        if (i > 0) total += 2 * c.s.schemeSpacing + c.plusW;
    }
    return total;
}

// Lay a group out along dir, its near edge at `start`.
void placeGroup(Ctx& c, const QStringList& ids, bool horizontal, QPointF dir, QPointF start) {
    QPointF at = start;
    for (int i = 0; i < ids.size(); ++i) {
        if (i > 0) at += dir * (2 * c.s.schemeSpacing + c.plusW);
        QRectF b = box(c, ids[i]);
        QPointF a = anchor(c, ids[i], horizontal);
        double back = extent(b, a, -dir), fwd = extent(b, a, dir);
        moveTo(c, ids[i], horizontal, at + dir * back);
        at += dir * (back + fwd);
    }
}

// How much room an arrow needs along `dir` for its text and its reagent structures.
double arrowNeed(Ctx& c, const Step& st, const Arrow& a, QPointF dir, bool horizontal) {
    const Style& s = c.s;
    Arrow probe = a;
    probe.via.clear();
    probe.x2 = probe.x1 + dir.x() * 0.01;
    probe.y2 = probe.y1 + dir.y() * 0.01;
    ArrowGeom g = c.r.arrowGeom(probe, &c.d);
    double textNeed = g.textRect.isNull() ? 0
                      : horizontal        ? g.textRect.width() + s.annotationSize * 1.4
                                          : g.textRect.height() + s.annotationSize;
    double agentsNeed = 0;
    for (const auto& id : st.agents) {
        if (!c.d.molecule(id)) continue;
        QRectF b = box(c, id);
        agentsNeed += (horizontal ? b.width() : b.height()) + s.schemeSpacing;
    }
    return std::max({s.arrowMinLength, textNeed, agentsNeed + s.schemeSpacing});
}

// Reagent structures sit beside the shaft: above a horizontal arrow (over its text),
// to the right of a vertical one (beyond its text). Returns the ones it moved.
QStringList placeAgents(Ctx& c, const Step& st, const Arrow& a, bool horizontal, QPointF tail, QPointF head,
                        const QSet<QString>* only) {
    const Style& s = c.s;
    const double gap = s.schemeSpacing;
    QStringList ids;
    for (const auto& id : st.agents)
        if (c.d.molecule(id) && (!only || only->contains(id))) ids << id;
    if (ids.isEmpty()) return ids;
    ArrowGeom ag = c.r.arrowGeom(a, &c.d);
    QPointF mid = (tail + head) / 2;
    double total = -gap;
    for (const auto& id : ids) total += (horizontal ? box(c, id).width() : box(c, id).height()) + gap;
    if (horizontal) {
        double top = ag.above.empty() ? mid.y() - s.arrowHeadWidth - s.fontSize * 0.4
                                      : ag.textRect.top() - s.fontSize * 0.4;
        double x = mid.x() - total / 2;
        for (const auto& id : ids) {
            QRectF b = box(c, id);
            c.d.molecule(id)->translate(QPointF(x - b.left(), top - b.bottom()) / s.bondLength);
            x += b.width() + gap;
        }
    } else {
        double left = (ag.above.empty() ? mid.x() + s.arrowHeadWidth : ag.textRect.right()) + gap;
        double y = mid.y() - total / 2;
        for (const auto& id : ids) {
            QRectF b = box(c, id);
            c.d.molecule(id)->translate(QPointF(left - b.left(), y - b.top()) / s.bondLength);
            y += b.height() + gap;
        }
    }
    return ids;
}

// ---------------------------------------------------------------------------
// Grid layout, used for an orthogonal arrange of a whole scheme.
//
// Every group of structures joined by "+" takes one cell of a lattice, and each step moves one
// cell along its arrow's direction (rounded to a quarter turn). Columns are as wide as their
// widest cell and rows as tall as their tallest, with the same gap everywhere, so every arrow
// runs from one cell's edge to the next one's: same length, straight, and meeting the structures
// on the row's or column's own centre line.

struct GridCell {
    QStringList ids;
    int col = 0, row = 0;
};

void layoutGridScheme(Ctx& c, const Scheme& scheme) {
    Document& d = c.d;
    const Style& s = c.s;
    const double bl = s.bondLength;

    std::vector<GridCell> cells;
    QHash<QString, int> cellOf;
    auto find = [&](const QStringList& ids) {
        for (const auto& id : ids)
            if (cellOf.contains(id)) return cellOf.value(id);
        return -1;
    };
    auto add = [&](const QStringList& ids, int col, int row) {
        cells.push_back({ids, col, row});
        const int idx = int(cells.size()) - 1;
        for (const auto& id : ids) cellOf.insert(id, idx);
        return idx;
    };
    // The rest of a group joins the cell one of its structures already sits in.
    auto attach = [&](int idx, const QStringList& ids) {
        for (const auto& id : ids)
            if (!cellOf.contains(id)) {
                cells[idx].ids << id;
                cellOf.insert(id, idx);
            }
        return idx;
    };
    auto taken = [&](int col, int row) {
        for (const auto& g : cells)
            if (g.col == col && g.row == row) return true;
        return false;
    };
    // Step aside along the same direction when the cell a step wants is already spoken for.
    auto clear = [&](int& col, int& row, int dc, int dr) {
        for (int k = 0; k < 64 && taken(col, row) && (dc || dr); ++k) { col += dc; row += dr; }
    };
    auto nextRow = [&] {
        int row = 0;
        for (const auto& g : cells) row = std::max(row, g.row + 1);
        return row;
    };
    auto firstCol = [&] {
        int col = 0;
        for (const auto& g : cells) col = std::min(col, g.col);
        return col;
    };

    struct Link { const Step* st; Arrow* a; int dc, dr, from, to; };
    std::vector<Link> links;

    for (const auto& st : scheme.steps) {
        Arrow* a = d.arrow(st.arrow);
        if (!a) continue;
        QStringList R, P;
        for (const auto& id : st.reactants) if (d.molecule(id)) R << id;
        for (const auto& id : st.products) if (d.molecule(id)) P << id;
        if (R.isEmpty() && P.isEmpty()) continue;

        // The direction the step was drawn in, rounded to a quarter turn.
        QPointF v = a->head() - a->tail();
        const double ang = snapAngle(std::atan2(v.y(), v.x()), M_PI / 2);
        const int dc = int(std::lround(std::cos(ang)));
        const int dr = int(std::lround(std::sin(ang)));

        int from = R.isEmpty() ? -1 : find(R);
        int to = P.isEmpty() ? -1 : find(P);
        if (from >= 0) attach(from, R);
        if (to >= 0) attach(to, P);
        if (from < 0 && !R.isEmpty()) {
            if (to >= 0) {  // a branch drawn into a structure that is already placed
                int col = cells[to].col - dc, row = cells[to].row - dr;
                clear(col, row, -dc, -dr);
                from = add(R, col, row);
            } else {  // a chain of its own: start it below everything placed so far
                from = add(R, 0, nextRow());
            }
        }
        if (to < 0 && !P.isEmpty()) {
            int col = (from >= 0 ? cells[from].col : 0) + dc;
            int row = (from >= 0 ? cells[from].row : 0) + dr;
            // The cell it would take is in use: this is a step carrying the scheme on, so it
            // starts a row of its own rather than being pushed further along the same one.
            if (taken(col, row)) {
                col = firstCol();
                row = nextRow();
            }
            to = add(P, col, row);
        }
        links.push_back({&st, a, dc, dr, from, to});
    }
    if (cells.empty()) return;

    // Each cell's size, measured around the line its arrows meet on: the structures' own centre,
    // so a name or number underneath hangs below it instead of pushing the arrow down.
    std::vector<double> cellW(cells.size(), 0);
    std::vector<double> cellUp(cells.size(), 0), cellDown(cells.size(), 0);
    for (size_t i = 0; i < cells.size(); ++i) {
        double w = 0, up = 0, down = 0;
        for (int k = 0; k < cells[i].ids.size(); ++k) {
            const QString& id = cells[i].ids[k];
            QRectF b = box(c, id);
            QRectF m = c.r.moleculeRect(*d.molecule(id), c.ov);
            if (k) w += 2 * s.schemeSpacing + c.plusW;
            w += b.width();
            up = std::max(up, m.center().y() - b.top());
            down = std::max(down, b.bottom() - m.center().y());
        }
        cellW[i] = w;
        cellUp[i] = up;
        cellDown[i] = down;
    }

    QMap<int, double> colW, rowUp, rowDown;
    for (size_t i = 0; i < cells.size(); ++i) {
        colW[cells[i].col] = std::max(colW.value(cells[i].col, 0.0), cellW[i]);
        rowUp[cells[i].row] = std::max(rowUp.value(cells[i].row, 0.0), cellUp[i]);
        rowDown[cells[i].row] = std::max(rowDown.value(cells[i].row, 0.0), cellDown[i]);
    }

    // One gap along each axis, big enough for every arrow on it, so they all come out the same length.
    double hGap = 0, vGap = 0;
    for (const auto& l : links) {
        const QPointF dir(l.dc, l.dr);
        if (l.dc) hGap = std::max(hGap, arrowNeed(c, *l.st, *l.a, dir, true));
        else if (l.dr) vGap = std::max(vGap, arrowNeed(c, *l.st, *l.a, dir, false));
        // Reagents sit above a horizontal arrow, so the row has to leave room for them.
        if (l.dc && l.from >= 0) {
            double tall = 0;
            for (const auto& id : l.st->agents)
                if (d.molecule(id)) tall = std::max(tall, box(c, id).height() + s.annotationSize * 2);
            if (tall > 0) rowUp[cells[l.from].row] = std::max(rowUp.value(cells[l.from].row, 0.0), tall);
        }
    }
    if (hGap <= 0) hGap = s.arrowMinLength;
    if (vGap <= 0) vGap = s.arrowMinLength;

    // Column edges and the centre line of each row.
    QMap<int, double> colX, rowAxis;
    double x = 0;
    for (int col = colW.firstKey(); col <= colW.lastKey(); ++col) {
        colX[col] = x;
        x += colW.value(col, 0.0) + hGap;
    }
    double y = 0;
    for (int row = rowUp.firstKey(); row <= rowUp.lastKey(); ++row) {
        y += rowUp.value(row, 0.0);
        rowAxis[row] = y;
        y += rowDown.value(row, 0.0) + vGap;
    }

    QHash<QString, QPointF> was;
    QHash<QString, QRectF> wasBox;
    for (const auto& m : d.molecules) {
        was.insert(m.id, m.center() * bl);
        wasBox.insert(m.id, box(c, m.id));
    }

    for (size_t i = 0; i < cells.size(); ++i) {
        const auto& g = cells[i];
        const double centre = colX.value(g.col) + colW.value(g.col, 0.0) / 2;
        const double axis = rowAxis.value(g.row);
        double at = centre - cellW[i] / 2;
        for (int k = 0; k < g.ids.size(); ++k) {
            Molecule* m = d.molecule(g.ids[k]);
            if (!m) continue;
            if (k) at += 2 * s.schemeSpacing + c.plusW;
            QRectF b = box(c, g.ids[k]);
            QRectF mr = c.r.moleculeRect(*m, c.ov);
            m->translate(QPointF(at - b.left(), axis - mr.center().y()) / bl);
            at += b.width();
        }
    }

    // The point on a cell's boundary that an arrow leaves from or arrives at.
    auto edge = [&](int idx, int dc, int dr) {
        const auto& g = cells[idx];
        const double left = colX.value(g.col), w = colW.value(g.col, 0.0);
        const double axis = rowAxis.value(g.row);
        if (dc) return QPointF(dc > 0 ? left + w : left, axis);
        return QPointF(left + w / 2, dr > 0 ? axis + rowDown.value(g.row, 0.0) : axis - rowUp.value(g.row, 0.0));
    };

    // Lay one arrow between two cells (or off one of them), and say which way its text should read.
    auto route = [&](Arrow* a, int from, int to, int dc, int dr) -> int {
        if (from >= 0 && from == to) return -1;  // both ends on one cell: nothing sensible to draw
        a->via.clear();
        const bool horizontal = dc != 0;
        const QPointF dir(dc, dr);
        const double gap = horizontal ? hGap : vGap;
        QPointF tail, head;
        bool alongRow = horizontal;
        if (from >= 0 && to >= 0) {
            const GridCell& A = cells[from];
            const GridCell& B = cells[to];
            if (A.row == B.row) {  // straight across the row
                const int step = B.col > A.col ? 1 : -1;
                tail = edge(from, step, 0);
                head = edge(to, -step, 0);
                alongRow = true;
            } else if (A.col == B.col) {  // straight down or up the column
                const int step = B.row > A.row ? 1 : -1;
                tail = edge(from, 0, step);
                head = edge(to, 0, -step);
                alongRow = false;
            } else {
                // Carrying the scheme to another row: out of this one, along the gap between the
                // rows where it crosses nothing, and into the next. Square corners throughout.
                const int step = B.row > A.row ? 1 : -1;
                tail = edge(from, 0, step);
                head = edge(to, 0, -step);
                const double between = (tail.y() + head.y()) / 2;
                a->via.push_back(QPointF(tail.x(), between) / bl);  // via is in model units
                a->via.push_back(QPointF(head.x(), between) / bl);
                alongRow = true;  // its text belongs on the long leg between the rows
            }
        } else if (from >= 0) {
            tail = edge(from, dc, dr);
            head = tail + dir * gap;
        } else if (to >= 0) {
            head = edge(to, -dc, -dr);
            tail = head - dir * gap;
        } else {
            return -1;
        }
        a->x1 = tail.x() / bl;
        a->y1 = tail.y() / bl;
        a->x2 = head.x() / bl;
        a->y2 = head.y() / bl;
        return alongRow ? 1 : 0;
    };

    for (const auto& l : links) {
        const int axis = route(l.a, l.from, l.to, l.dc, l.dr);
        if (axis < 0) continue;
        placeAgents(c, *l.st, *l.a, axis == 1, l.a->tail() * bl, l.a->head() * bl, nullptr);
    }

    // What the scheme doesn't own travels with the structure it was drawn beside: loose structures
    // (a reagent written with its own "+" text), captions and notes, and hand-drawn connectors.
    // How far a point is from a structure as it was drawn: zero anywhere on it, so a connector
    // drawn against a wide structure counts as touching it.
    auto wasAway = [&](const QString& id, QPointF at) {
        const QRectF b = wasBox.value(id);
        const double dx = std::max({b.left() - at.x(), 0.0, at.x() - b.right()});
        const double dy = std::max({b.top() - at.y(), 0.0, at.y() - b.bottom()});
        return std::hypot(dx, dy);
    };
    // `any` also considers the loose structures, which by then have been moved themselves: a "3 x"
    // or "+" written beside one should follow that one, not a cell further off.
    auto nearest = [&](QPointF at, double* away = nullptr, bool any = false) {
        QString best;
        double bestD = 1e18;
        auto consider = [&](const QString& id) {
            const double dist = wasAway(id, at);
            if (dist < bestD) { bestD = dist; best = id; }
        };
        if (any) {
            for (const auto& m : d.molecules) consider(m.id);
        } else {
            for (size_t i = 0; i < cells.size(); ++i)
                for (const auto& id : cells[i].ids) consider(id);
        }
        if (away) *away = bestD;
        return best;
    };
    auto shift = [&](QPointF at, bool any = false) {
        const QString id = nearest(at, nullptr, any);
        const Molecule* m = id.isEmpty() ? nullptr : d.molecule(id);
        return m ? m->center() * bl - was.value(id) : QPointF();
    };

    for (auto& m : d.molecules) {
        if (cellOf.contains(m.id)) continue;
        m.translate(shift(was.value(m.id)) / bl);
    }
    for (auto& tb : d.texts) {
        const QPointF by = shift(QPointF(tb.x, tb.y) * bl, true) / bl;
        tb.x += by.x();
        tb.y += by.y();
    }
    // Brackets travel with the structure they enclose, like the text beside one.
    for (auto& k : d.brackets) k.translate(shift(k.rect().center() * bl, true) / bl);

    QSet<QString> routed;
    for (const auto& l : links) routed.insert(l.a->id);
    for (auto& a : d.arrows) {
        if (routed.contains(a.id)) continue;
        // A connector drawn by hand between two structures is re-routed between their cells;
        // anything else just travels along.
        double fd = 0, td = 0;
        const QString from = nearest(a.tail() * bl, &fd), to = nearest(a.head() * bl, &td);
        const int fc = from.isEmpty() ? -1 : cellOf.value(from, -1);
        const int tc = to.isEmpty() ? -1 : cellOf.value(to, -1);
        const double reach = 4 * bl;  // drawn against a structure rather than merely somewhere near it
        if (fc >= 0 && tc >= 0 && fc != tc && fd < reach && td < reach) {
            QPointF v = a.head() - a.tail();
            const double ang = snapAngle(std::atan2(v.y(), v.x()), M_PI / 2);
            route(&a, fc, tc, int(std::lround(std::cos(ang))), int(std::lround(std::sin(ang))));
        } else {
            a.translate(shift((a.tail() + a.head()) * bl / 2, true) / bl);
        }
    }
}

}  // namespace

void layoutSchemes(Document& d, const Renderer& r, const ChemOverlay& ov, const QSet<QString>* only, bool orthogonal) {
    const Style& s = r.style();
    const double bl = s.bondLength;
    // How far arrow directions are rounded: eighths of a turn normally, quarters for a strict grid.
    const double angleStep = orthogonal ? M_PI / 2 : M_PI / 4;
    Ctx c{d, r, ov, s, r.runsWidth({{"+"}}, FontSpec{s.font, s.fontSize * 1.3})};
    const double gap = s.schemeSpacing;

    for (const auto& scheme : d.schemes) {
        // A whole-scheme orthogonal arrange is a grid: cells, uniform gaps, direct arrows.
        // With a selection, the rest of the drawing stays put, so the arrows are only squared up.
        if (orthogonal && !only) {
            layoutGridScheme(c, scheme);
            continue;
        }
        QSet<QString> placed;
        std::vector<QRectF> occupied;
        // Rows wrap at the page width measured from where the scheme starts.
        double x0 = 1e18;
        for (const auto& st : scheme.steps) {
            for (const auto& list : {st.reactants, st.products})
                for (const auto& id : list) if (d.molecule(id)) x0 = std::min(x0, box(c, id).left());
            if (const Arrow* a = d.arrow(st.arrow)) x0 = std::min(x0, std::min(a->x1, a->x2) * bl);
        }
        // Only a plain left-to-right chain wraps into rows; a scheme that already uses other
        // directions is a 2-D design, and wrapping would scramble it.
        bool linear = true;
        for (const auto& st : scheme.steps) {
            if (const Arrow* a = d.arrow(st.arrow)) {
                QPointF v = a->head() - a->tail();
                linear &= std::abs(snapAngle(std::atan2(v.y(), v.x()), angleStep)) < 1e-6;
            }
        }
        auto rowBottom = [&] {
            double b = -1e18;
            for (const auto& o : occupied) b = std::max(b, o.bottom());
            return b;
        };
        auto remember = [&](const QStringList& ids) {
            for (const auto& id : ids) { occupied.push_back(box(c, id)); placed.insert(id); }
        };
        auto movable = [&](const QString& id) { return !only || only->contains(id); };
        auto active = [&](const Step& st) {
            if (!only || only->contains(st.arrow)) return true;
            bool r = false, p = false;
            for (const auto& id : st.reactants) r |= only->contains(id);
            for (const auto& id : st.products) p |= only->contains(id);
            return r && p;
        };
        if (only) {
            // Partial arrange: what isn't selected is already where the user wants it.
            linear = false;  // and rows never re-wrap
            for (const auto& m : d.molecules)
                if (!movable(m.id)) { placed.insert(m.id); occupied.push_back(box(c, m.id)); }
            for (const auto& a : d.arrows) {
                bool used = false;
                for (const auto& st : scheme.steps) used |= st.arrow == a.id && active(st);
                if (!used) occupied.push_back(r.arrowGeom(a, &d).bounds);
            }
        }
        auto collides = [&](const QStringList& ids) {
            for (const auto& id : ids) {
                QRectF b = box(c, id).adjusted(-gap / 2, -gap / 2, gap / 2, gap / 2);
                for (const auto& o : occupied) if (b.intersects(o)) return true;
            }
            return false;
        };

        for (const auto& st : scheme.steps) {
            Arrow* a = d.arrow(st.arrow);
            if (!a || !active(st)) continue;
            a->via.clear();
            QStringList R, P;
            for (const auto& id : st.reactants) if (d.molecule(id)) R << id;
            for (const auto& id : st.products) if (d.molecule(id)) P << id;

            // Keep the arrow's direction, tidied to the nearest 45° (or 90° for a strict grid).
            QPointF v = a->head() - a->tail();
            double ang = snapAngle(std::atan2(v.y(), v.x()), angleStep);
            QPointF dir(std::cos(ang), std::sin(ang));
            if (std::abs(dir.x()) < 1e-9) dir.setX(0);
            if (std::abs(dir.y()) < 1e-9) dir.setY(0);
            const bool horizontal = std::abs(dir.x()) > 0.7;

            // Arrow length: the style minimum, or enough for its text and reagents.
            const double L = arrowNeed(c, st, *a, dir, horizontal);

            // Where does the arrow go? Anchor it on whichever side is already laid out.
            QString rAnchor, pAnchor;
            for (const auto& id : R) if (placed.contains(id)) rAnchor = id;
            for (const auto& id : P) if (placed.contains(id)) { pAnchor = id; break; }
            QPointF tail, head;
            if (!rAnchor.isEmpty() || pAnchor.isEmpty()) {
                // Start from the reactants: placed ones stay; the first step keeps its first structure in place.
                if (rAnchor.isEmpty() && !R.isEmpty()) {
                    QPointF keep = anchor(c, R.front(), horizontal);
                    QPointF start = keep - dir * extent(box(c, R.front()), keep, -dir);
                    placeGroup(c, R, horizontal, dir, start);
                    remember(R);
                    rAnchor = R.back();
                }
                if (!rAnchor.isEmpty()) {
                    QPointF ap = anchor(c, rAnchor, horizontal);
                    tail = ap + dir * (extent(box(c, rAnchor), ap, dir) + gap);
                } else {
                    tail = a->tail() * bl;  // no reactants: the arrow stays where it starts
                }
                head = tail + dir * L;
                if (!pAnchor.isEmpty()) {
                    // Both ends already laid out (a ring closing back): just join them.
                    QPointF pp = anchor(c, pAnchor, horizontal);
                    QPointF toward = unit(pp - tail);
                    head = pp - toward * (extent(box(c, pAnchor), pp, -toward) + gap);
                } else if (!P.isEmpty()) {
                    QPointF start = head + dir * gap;
                    // Long left-to-right rows wrap: the product starts the next row.
                    if (linear && start.x() + groupLength(c, P, horizontal, dir) > x0 + s.pageWidth &&
                        start.x() > x0 + s.pageWidth * 0.3) {
                        double half = 0;
                        for (const auto& id : P) {
                            QPointF ap = anchor(c, id, horizontal);
                            half = std::max(half, extent(box(c, id), ap, QPointF(0, -1)));
                        }
                        start = QPointF(x0, rowBottom() + s.rowSpacing + half);
                    }
                    placeGroup(c, P, horizontal, dir, start);
                    // Push past anything already there, stretching the arrow to follow.
                    for (int k = 0; k < 30 && collides(P); ++k) {
                        for (const auto& id : P) d.molecule(id)->translate(dir);
                        if (start.x() != x0 || !horizontal) head += dir * bl;
                    }
                    remember(P);
                }
            } else {
                // Converging branch (e.g. a second route into a structure already drawn): the product
                // stays put and the arrow and its reactants line up behind it.
                QPointF pp = anchor(c, pAnchor, horizontal);
                head = pp - dir * (extent(box(c, pAnchor), pp, -dir) + gap);
                tail = head - dir * L;
                if (!R.isEmpty()) {
                    double len = groupLength(c, R, horizontal, dir);
                    placeGroup(c, R, horizontal, dir, tail - dir * (gap + len));
                    for (int k = 0; k < 30 && collides(R); ++k) {
                        for (const auto& id : R) d.molecule(id)->translate(-dir);
                        tail -= dir * bl;
                    }
                    remember(R);
                }
                for (const auto& id : P) placed.insert(id);
            }

            a->x1 = tail.x() / bl;
            a->y1 = tail.y() / bl;
            a->x2 = head.x() / bl;
            a->y2 = head.y() / bl;

            // Reagent structures sit beside the shaft: above a horizontal arrow (over its text),
            // to the right of a vertical one (beyond its text).
            QStringList agentsToMove = placeAgents(c, st, *a, horizontal, tail, head, only);
            if (!agentsToMove.isEmpty()) remember(agentsToMove);
            occupied.push_back(r.arrowGeom(*a, &d).bounds);
        }
    }
}

}  // namespace cd::layout
