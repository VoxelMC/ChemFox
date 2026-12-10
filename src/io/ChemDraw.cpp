#include "io/ChemDraw.h"

#include "core/chem/Chem.h"
#include "core/model/Geometry.h"
#include "io/Cdx.h"
#include "render/Renderer.h"
#include "style/Style.h"

#include <QFile>
#include <QGuiApplication>
#include <algorithm>
#include <cmath>

namespace cd::io {

namespace {

using cdx::Drawing;

double median(std::vector<double> v, double fallback) {
    if (v.empty()) return fallback;
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

// Move each molecule from RDKit's coordinates onto the drawing (ChemDraw points), using the atoms
// whose ChemDraw node positions are known: a scale and offset fitted per molecule.
void placeOnDrawing(chem::ChemDrawContent& c, const Drawing& dr) {
    struct Fit { double s = 0; QPointF t; int pairs = 0; };
    std::vector<Fit> fits(c.molecules.size());
    std::vector<double> scales;
    for (size_t i = 0; i < c.molecules.size(); ++i) {
        std::vector<std::pair<QPointF, QPointF>> pairs;  // (RDKit position, ChemDraw position)
        const auto& m = c.molecules[i];
        for (size_t k = 0; k < m.atoms.size() && k < c.nodeIds[i].size(); ++k) {
            auto it = dr.nodes.constFind(c.nodeIds[i][k]);
            if (it != dr.nodes.constEnd()) pairs.push_back({m.atoms[k].pos(), *it});
        }
        Fit& f = fits[i];
        f.pairs = int(pairs.size());
        if (pairs.empty()) continue;
        QPointF pm, qm;
        for (const auto& [p, q] : pairs) { pm += p; qm += q; }
        pm /= double(pairs.size());
        qm /= double(pairs.size());
        double num = 0, den = 0;
        for (const auto& [p, q] : pairs) {
            num += QPointF::dotProduct(p - pm, q - qm);
            den += QPointF::dotProduct(p - pm, p - pm);
        }
        if (pairs.size() >= 2 && den > 1e-9 && num > 0) {
            f.s = num / den;
            f.t = qm - f.s * pm;
            scales.push_back(f.s);
        } else {
            f.t = qm - pm;  // scale filled in below; the offset is fixed once it is known
            f.pairs = -int(pairs.size());
        }
    }
    // RDKit units are bonds; ChemDraw's are points. Without any fit, the document bond length relates them.
    const double s = median(scales, dr.bondLength > 0 ? dr.bondLength : 30.0);
    for (size_t i = 0; i < c.molecules.size(); ++i) {
        auto& m = c.molecules[i];
        Fit& f = fits[i];
        if (f.pairs < 0) {  // one usable atom: global scale, offset from that atom
            QPointF p, q;
            for (size_t k = 0; k < m.atoms.size() && k < c.nodeIds[i].size(); ++k) {
                auto it = dr.nodes.constFind(c.nodeIds[i][k]);
                if (it != dr.nodes.constEnd()) { p = m.atoms[k].pos(); q = *it; break; }
            }
            f = {s, q - s * p, 1};
        } else if (f.pairs == 0) {
            f.s = s;
            const QRectF box = dr.fragmentBoxes.value(c.fragmentIds[i]);
            f.t = box.isValid() ? box.center() - s * m.bounds().center() : QPointF();
        }
        for (auto& a : m.atoms) a.setPos(f.s * a.pos() + f.t);
    }
}

QString markup(const cdx::Text& t) {
    if (!t.bold) return t.text;
    QStringList lines = t.text.split('\n');
    for (auto& l : lines)
        if (!(l = l.trimmed()).isEmpty()) l = "**" + l + "**";
    return lines.join('\n');
}

// A text box where ChemDraw had the text: same centre (or left/right edge, as it was aligned), measured
// with ChemFox's own font when it can be.
TextBox textBox(const cdx::Text& t, double u, double captionSize, const Renderer* r) {
    TextBox b;
    b.text = markup(t);
    b.align = t.align;
    const QRectF box = t.rect();
    b.x = box.left() * u;
    b.y = box.top() * u;
    if (r && t.box.isValid()) {
        QRectF m = r->textRect(b);
        // Text ChemDraw drew smaller than its normal captions (annotations such as "Rxn") stays that much
        // smaller than ChemFox's text instead of covering atoms. Everything else uses the style's size.
        if (captionSize > 0 && t.size > 0 && t.size < captionSize * 0.95) {
            b.size = r->textFont(b).size * t.size / captionSize;
            m = r->textRect(b);
        }
        const double w = r->toModel({m.width(), 0}).x(), h = r->toModel({0, m.height()}).y();
        const double cx = box.center().x() * u, cy = box.center().y() * u;
        b.x = t.align == "center" ? cx - w / 2 : t.align == "right" ? box.right() * u - w : box.left() * u;
        b.y = cy - h / 2;
    }
    return b;
}

// A ChemDraw arc becomes a curved arrow with free ends; everything else a straight reaction arrow.
void addArrow(Document& d, const cdx::Arrow& a, double u, QString* straightId) {
    const QPointF tail = a.tail * u, head = a.head * u;
    if (a.arcCenter) {
        const QPointF c = *a.arcCenter * u, mid = (tail + head) / 2;
        const double r = geom::len(tail - c), chord = geom::len(head - tail);
        if (chord > 1e-6 && r > 1e-6) {
            QPointF dir = mid - c;
            const double dl = geom::len(dir);
            dir = dl > 1e-9 ? dir / dl : geom::perp((head - tail) / chord);
            if (std::abs(a.angularSize) > 180) dir = -dir;
            const QPointF top = c + dir * r;  // the arc's midpoint
            CurvedArrow ca;
            ca.id = d.newId("e");
            ca.from.x = tail.x(); ca.from.y = tail.y();
            ca.to.x = head.x(); ca.to.y = head.y();
            ca.half = a.headPos.startsWith("Half");
            ca.bulge = QPointF::dotProduct(top - mid, geom::perp((head - tail) / chord)) / chord;
            ca.manual = true;
            d.curved.push_back(ca);
            return;
        }
    }
    Arrow r;
    r.id = d.newId("r");
    r.x1 = tail.x(); r.y1 = tail.y();
    r.x2 = head.x(); r.y2 = head.y();
    const bool halfHeads = a.headPos.startsWith("Half") && a.tailPos.startsWith("Half");
    if (!a.noGo.isEmpty()) r.kind = ArrowKind::Crossed;
    else if (a.equilibrium || (a.shaftSpacing > 0 && halfHeads)) r.kind = ArrowKind::Equilibrium;
    else if (a.retro || a.shaftSpacing > 0) r.kind = ArrowKind::Retro;
    else if (a.resonance || (a.headPos == "Full" && a.tailPos == "Full")) r.kind = ArrowKind::Resonance;
    else if (a.dashed) r.kind = ArrowKind::Dashed;
    if (r.kind == ArrowKind::Forward || r.kind == ArrowKind::Dashed) {
        if (a.headPos == "None") r.headStyle = "none";
        else if (a.headPos.startsWith("Half")) r.headStyle = "half";
        else if (a.headType == "Angle") r.headStyle = "open";
        if (a.tailPos == "Full") r.bothHeads = true;
    }
    if (a.dashed && r.kind != ArrowKind::Dashed) r.line = "dashed";
    d.arrows.push_back(r);
    *straightId = r.id;
}

QRectF boundsOf(const Document& d, const QStringList& ids) {
    QRectF r;
    for (const auto& id : ids)
        if (const Molecule* m = d.molecule(id)) r |= m->bounds().adjusted(-0.01, -0.01, 0.01, 0.01);
    return r;
}

// A straight arrow from the reactants to the products, along whichever axis separates them more:
// for files whose steps name no arrow RDKit or we could find.
Arrow arrowBetween(const QRectF& from, const QRectF& to) {
    constexpr double gap = 0.6;
    Arrow a;
    const QPointF c1 = from.center(), c2 = to.center();
    const bool across = std::abs(c2.x() - c1.x()) >= std::abs(c2.y() - c1.y());
    const double sign = across ? (c2.x() >= c1.x() ? 1 : -1) : (c2.y() >= c1.y() ? 1 : -1);
    if (across) {
        a.y1 = a.y2 = (c1.y() + c2.y()) / 2;
        a.x1 = (sign > 0 ? from.right() : from.left()) + sign * gap;
        a.x2 = (sign > 0 ? to.left() : to.right()) - sign * gap;
        if ((a.x2 - a.x1) * sign < 1.0) { const double m = (c1.x() + c2.x()) / 2; a.x1 = m - sign * 0.75; a.x2 = m + sign * 0.75; }
    } else {
        a.x1 = a.x2 = (c1.x() + c2.x()) / 2;
        a.y1 = (sign > 0 ? from.bottom() : from.top()) + sign * gap;
        a.y2 = (sign > 0 ? to.top() : to.bottom()) - sign * gap;
        if ((a.y2 - a.y1) * sign < 1.0) { const double m = (c1.y() + c2.y()) / 2; a.y1 = m - sign * 0.75; a.y2 = m + sign * 0.75; }
    }
    return a;
}

}  // namespace

bool isChemDrawPath(const QString& path) {
    const QString lower = path.toLower();
    return lower.endsWith(".cdx") || lower.endsWith(".cdxml");
}

std::optional<Document> chemDrawDocument(const QByteArray& data, QString* error) {
    QString chemError;
    chem::ChemDrawContent content = chem::fromChemDraw(data, &chemError);
    const Drawing dr = cdx::parseDrawing(data).value_or(Drawing{});
    if (content.molecules.empty() && dr.arrows.empty() && dr.texts.empty()) {
        if (error) *error = chemError.isEmpty() ? "Nothing to import" : chemError;
        return std::nullopt;
    }
    placeOnDrawing(content, dr);

    // Model units are bonds: one scale for everything, from the structures' median bond.
    std::vector<double> lens;
    for (const auto& m : content.molecules)
        for (const auto& b : m.bonds) lens.push_back(geom::len(m.atom(b.a)->pos() - m.atom(b.b)->pos()));
    const double bondPt = median(lens, dr.bondLength > 0 ? dr.bondLength : 30.0);
    const double u = bondPt > 1e-6 ? 1.0 / bondPt : 1.0 / 30;

    Document d;
    QHash<quint32, QStringList> molsOfFragment;
    for (size_t i = 0; i < content.molecules.size(); ++i) {
        const quint32 frag = content.fragmentIds[i];
        if (frag && dr.labelFragments.contains(frag)) continue;  // text ChemDraw tried to read as atoms
        Molecule m = std::move(content.molecules[i]);
        for (auto& a : m.atoms) a.setPos(a.pos() * u);
        QHash<QString, QString> rename;
        for (auto& a : m.atoms) rename[a.id] = d.newId("a");
        m.renameAtoms(rename);
        for (auto& b : m.bonds) b.id = d.newId("b");
        m.id = d.newId("m");
        molsOfFragment[frag] << m.id;
        d.molecules.push_back(std::move(m));
    }
    // The molecules of a fragment or group, left to right (a group lists them in drawing order, and
    // ChemFox puts a "+" between neighbours in a step).
    auto molecules = [&](quint32 id) {
        QStringList out;
        for (quint32 f : dr.parts.value(id, {id})) out << molsOfFragment.value(f);
        std::stable_sort(out.begin(), out.end(), [&](const QString& a, const QString& b) {
            return d.molecule(a)->bounds().center().x() < d.molecule(b)->bounds().center().x();
        });
        return out;
    };
    QHash<quint32, const cdx::Text*> textById;
    for (const auto& t : dr.texts)
        if (t.id) textById[t.id] = &t;
    auto label = [&](quint32 id) -> const cdx::Text* {
        if (auto it = dr.labelFragments.constFind(id); it != dr.labelFragments.constEnd()) return &*it;
        return textById.value(id);
    };

    std::vector<QString> arrowIds(dr.arrows.size());
    for (size_t i = 0; i < dr.arrows.size(); ++i) addArrow(d, dr.arrows[i], u, &arrowIds[i]);

    QSet<quint32> usedLabels;
    // Reactant and product areas of each step. Where ChemDraw drew its own "+" in one, that "+" is kept
    // and ChemFox's automatic one is switched off for that side (Step::noPlus).
    struct Side { size_t scheme, step; bool products; QRectF area; };
    std::vector<Side> sides;
    for (const auto& steps : dr.schemes) {
        Scheme scheme;
        scheme.id = d.newId("s");
        for (const auto& st : steps) {
            Step step;
            for (quint32 id : st.reactants) step.reactants << molecules(id);
            for (quint32 id : st.products) step.products << molecules(id);
            int ai = -1;
            for (quint32 id : st.arrows)
                if ((ai = dr.arrowIndex(id)) >= 0) break;
            Arrow* arrow = ai >= 0 ? d.arrow(arrowIds[ai]) : nullptr;
            QStringList above, below;
            for (auto [ids, lines] : {std::pair{&st.above, &above}, std::pair{&st.below, &below}})
                for (quint32 id : *ids) {
                    if (const auto* t = arrow ? label(id) : nullptr) {
                        *lines << markup(*t);
                        usedLabels.insert(id);
                    } else {
                        step.agents << molecules(id);
                    }
                }
            if (arrow) {
                if (!above.isEmpty()) arrow->above = above.join('\n');
                if (!below.isEmpty()) arrow->below = below.join('\n');
            }
            step.reactants.removeDuplicates();
            step.products.removeDuplicates();
            if (step.reactants.isEmpty() || step.products.isEmpty()) continue;
            if (!arrow && ai < 0) {  // the step names no arrow we know: draw one between the two sides
                Arrow a = arrowBetween(boundsOf(d, step.reactants), boundsOf(d, step.products));
                a.id = d.newId("r");
                d.arrows.push_back(a);
                arrow = &d.arrows.back();
            }
            if (!arrow) continue;  // a curved arrow: keep it as drawn, without a scheme step
            step.arrow = arrow->id;
            const size_t si = d.schemes.size(), ti = scheme.steps.size();
            sides.push_back({si, ti, false, boundsOf(d, step.reactants).adjusted(-0.3, -0.3, 0.3, 0.3)});
            sides.push_back({si, ti, true, boundsOf(d, step.products).adjusted(-0.3, -0.3, 0.3, 0.3)});
            scheme.steps.push_back(step);
        }
        if (!scheme.steps.empty()) d.schemes.push_back(std::move(scheme));
    }

    std::optional<Renderer> renderer;
    if (QGuiApplication::instance()) renderer.emplace(styles::resolveNamed(d.styleName));
    const Renderer* r = renderer ? &*renderer : nullptr;
    auto addText = [&](const cdx::Text& t) {
        if (t.text.trimmed() == "+")
            for (const Side& sd : sides)
                if (sd.area.contains(t.rect().center() * u)) {
                    Step& st = d.schemes[sd.scheme].steps[sd.step];
                    for (const auto& id : sd.products ? st.products : st.reactants)
                        if (!st.noPlus.contains(id)) st.noPlus << id;
                }
        TextBox b = textBox(t, u, dr.captionSize, r);
        b.id = d.newId("t");
        d.texts.push_back(b);
    };
    for (const auto& t : dr.texts)
        if (!t.id || !usedLabels.contains(t.id)) addText(t);
    for (auto it = dr.labelFragments.constBegin(); it != dr.labelFragments.constEnd(); ++it)
        if (!usedLabels.contains(it.key())) addText(*it);
    for (const QPointF& p : dr.plusSigns) {
        cdx::Text t;
        t.text = "+";
        t.box = QRectF(p - QPointF(3, 4), QSizeF(6, 8));
        t.align = "center";
        addText(t);
    }

    // Centre the drawing on the origin.
    QRectF all;
    for (const auto& m : d.molecules) all |= m.bounds();
    for (const auto& a : d.arrows) all |= QRectF(a.tail(), a.head()).normalized();
    for (const auto& t : d.texts) all |= QRectF(t.x, t.y, 0.01, 0.01);
    for (const auto& c : d.curved) all |= QRectF(c.from.pos(), c.to.pos()).normalized();
    const QPointF off = -all.center();
    for (auto& m : d.molecules) m.translate(off);
    for (auto& a : d.arrows) a.translate(off);
    for (auto& t : d.texts) { t.x += off.x(); t.y += off.y(); }
    for (auto& c : d.curved) {
        c.from.x += off.x(); c.from.y += off.y();
        c.to.x += off.x(); c.to.y += off.y();
    }
    return d;
}

std::optional<Document> loadChemDraw(const QString& path, QString* error) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = f.errorString();
        return std::nullopt;
    }
    return chemDrawDocument(f.readAll(), error);
}

}  // namespace cd::io
