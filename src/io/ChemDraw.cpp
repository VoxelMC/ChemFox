#include "io/ChemDraw.h"

#include "core/chem/Chem.h"

#include <QFile>
#include <cmath>

namespace cd::io {

namespace {

constexpr double kArrowGap = 0.6;  // bond units between an arrow end and the structures

QRectF boundsOf(const Document& d, const QStringList& ids) {
    QRectF r;
    for (const auto& id : ids)
        if (const Molecule* m = d.molecule(id)) r |= m->bounds().adjusted(-0.01, -0.01, 0.01, 0.01);
    return r;
}

// A straight arrow from the reactants to the products, along whichever axis separates them more.
Arrow arrowBetween(const QRectF& from, const QRectF& to) {
    Arrow a;
    const QPointF c1 = from.center(), c2 = to.center();
    if (std::abs(c2.x() - c1.x()) >= std::abs(c2.y() - c1.y())) {
        const double sign = c2.x() >= c1.x() ? 1 : -1;
        const double y = (c1.y() + c2.y()) / 2;
        a.x1 = (sign > 0 ? from.right() : from.left()) + sign * kArrowGap;
        a.x2 = (sign > 0 ? to.left() : to.right()) - sign * kArrowGap;
        a.y1 = a.y2 = y;
        if ((a.x2 - a.x1) * sign < 1.0) {  // overlapping or touching: a short arrow between the centres
            const double mid = (c1.x() + c2.x()) / 2;
            a.x1 = mid - sign * 0.75;
            a.x2 = mid + sign * 0.75;
        }
    } else {
        const double sign = c2.y() >= c1.y() ? 1 : -1;
        const double x = (c1.x() + c2.x()) / 2;
        a.y1 = (sign > 0 ? from.bottom() : from.top()) + sign * kArrowGap;
        a.y2 = (sign > 0 ? to.top() : to.bottom()) - sign * kArrowGap;
        a.x1 = a.x2 = x;
        if ((a.y2 - a.y1) * sign < 1.0) {
            const double mid = (c1.y() + c2.y()) / 2;
            a.y1 = mid - sign * 0.75;
            a.y2 = mid + sign * 0.75;
        }
    }
    return a;
}

}  // namespace

bool isChemDrawPath(const QString& path) {
    const QString lower = path.toLower();
    return lower.endsWith(".cdx") || lower.endsWith(".cdxml");
}

std::optional<Document> chemDrawDocument(const QByteArray& data, QString* error) {
    chem::ChemDrawContent content = chem::fromChemDraw(data, error);
    if (content.molecules.empty()) return std::nullopt;

    Document d;
    QStringList molIds;
    for (auto& m : content.molecules) {
        QHash<QString, QString> rename;
        for (auto& a : m.atoms) rename[a.id] = d.newId("a");
        m.renameAtoms(rename);
        for (auto& b : m.bonds) b.id = d.newId("b");
        m.id = d.newId("m");
        molIds << m.id;
        d.molecules.push_back(std::move(m));
    }
    auto ids = [&](const std::vector<int>& idx) {
        QStringList out;
        for (int i : idx)
            if (i >= 0 && i < molIds.size()) out << molIds[i];
        return out;
    };
    for (const auto& steps : content.schemes) {
        Scheme scheme;
        scheme.id = d.newId("s");
        for (const auto& st : steps) {
            Step step;
            step.reactants = ids(st.reactants);
            step.agents = ids(st.agents);
            step.products = ids(st.products);
            if (step.reactants.isEmpty() || step.products.isEmpty()) continue;
            Arrow a = arrowBetween(boundsOf(d, step.reactants), boundsOf(d, step.products));
            a.id = d.newId("r");
            step.arrow = a.id;
            d.arrows.push_back(a);
            scheme.steps.push_back(step);
        }
        if (!scheme.steps.empty()) d.schemes.push_back(std::move(scheme));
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
