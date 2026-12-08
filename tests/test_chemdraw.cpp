#include "core/chem/Chem.h"
#include "editor/Canvas.h"
#include "io/ChemDraw.h"

#include "app.h"

#include <QFile>
#include <QLineF>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using namespace cd;
using Catch::Approx;

namespace {

QString fixture(const char* name) { return QString(CHEMFOX_SOURCE_DIR "/tests/data/chemdraw/") + name; }

Document load(const char* name) {
    QString err;
    auto d = io::loadChemDraw(fixture(name), &err);
    INFO(name << ": " << err.toStdString());
    REQUIRE(d.has_value());
    return *d;
}

double bondLength(const Molecule& m, const Bond& b) { return QLineF(m.atom(b.a)->pos(), m.atom(b.b)->pos()).length(); }

int countStereo(const Molecule& m, BondStereo s) {
    int n = 0;
    for (const auto& b : m.bonds) n += b.stereo == s;
    return n;
}

}  // namespace

TEST_CASE("ChemDraw: CDXML keeps the drawn structure, layout and hashes") {
    Document d = load("ring-stereo1.cdxml");
    REQUIRE(d.molecules.size() == 1);
    const Molecule& m = d.molecules[0];
    CHECK(m.atoms.size() == 10);
    CHECK(m.bonds.size() == 11);
    CHECK(chem::smiles(m) == chem::smiles(*chem::fromSmiles("C1CC[C@H]2CCCC[C@H]2C1")));  // trans-decalin
    // ChemDraw's 2D layout, scaled to bond units: every bond the same length, not a fresh RDKit layout.
    for (const auto& b : m.bonds) CHECK(bondLength(m, b) == Approx(1.0).margin(0.01));
    // The two hashes drawn in the file, narrow end at the ring-fusion carbons (three neighbours each).
    CHECK(countStereo(m, BondStereo::Hash) == 2);
    CHECK(countStereo(m, BondStereo::Wedge) == 0);
    for (const auto& b : m.bonds)
        if (b.stereo == BondStereo::Hash) CHECK(m.neighbors(b.a).size() == 3);
    CHECK(d.arrows.empty());
    CHECK(d.schemes.empty());
}

TEST_CASE("ChemDraw: binary CDX reads the same as its CDXML") {
    if (!chem::canReadCdx()) SKIP("this RDKit was built without the ChemDraw CDX parser");
    Document cdx = load("ring-stereo1.cdx"), xml = load("ring-stereo1.cdxml");
    REQUIRE(cdx.molecules.size() == 1);
    const Molecule &a = cdx.molecules[0], &b = xml.molecules[0];
    CHECK(chem::smiles(a) == chem::smiles(b));
    REQUIRE(a.atoms.size() == b.atoms.size());
    for (size_t i = 0; i < a.atoms.size(); ++i) {
        CHECK(a.atoms[i].x == Approx(b.atoms[i].x).margin(1e-3));
        CHECK(a.atoms[i].y == Approx(b.atoms[i].y).margin(1e-3));
    }
    REQUIRE(a.bonds.size() == b.bonds.size());
    for (size_t i = 0; i < a.bonds.size(); ++i) CHECK(a.bonds[i].stereo == b.bonds[i].stereo);
}

TEST_CASE("ChemDraw: a reaction scheme becomes a scheme step with an arrow") {
    Document d = load("rxn1.cdxml");
    REQUIRE(d.molecules.size() == 3);
    REQUIRE(d.schemes.size() == 1);
    REQUIRE(d.schemes[0].steps.size() == 1);
    REQUIRE(d.arrows.size() == 1);
    const Step& st = d.schemes[0].steps[0];
    REQUIRE(st.reactants.size() == 2);
    REQUIRE(st.products.size() == 1);
    CHECK(st.agents.isEmpty());
    CHECK(st.arrow == d.arrows[0].id);

    const Molecule *r1 = d.molecule(st.reactants[0]), *r2 = d.molecule(st.reactants[1]), *p = d.molecule(st.products[0]);
    REQUIRE((r1 && r2 && p));
    CHECK(chem::smiles(*r1) == "Clc1ccccc1");
    CHECK(chem::smiles(*p) == "c1ccc(-c2ccccc2)cc1");
    // Atom maps survive.
    int mapped = 0;
    for (const auto& a : p->atoms) mapped += a.map > 0;
    CHECK(mapped == 12);
    // The drawing's left-to-right order, without overlaps, and the arrow in the gap pointing at the product.
    CHECK(r1->bounds().right() < r2->bounds().left());
    CHECK(r2->bounds().right() < p->bounds().left());
    const Arrow& a = d.arrows[0];
    CHECK(a.x1 > r2->bounds().right());
    CHECK(a.x2 < p->bounds().left());
    CHECK(a.x2 - a.x1 > 1.0);
    CHECK(a.y1 == Approx(a.y2));
    // The drawing as a whole is centred on the origin.
    QRectF all;
    for (const auto& m : d.molecules) all |= m.bounds();
    CHECK(all.center().x() == Approx(0).margin(1e-6));
    CHECK(all.center().y() == Approx(0).margin(1e-6));
}

TEST_CASE("ChemDraw: agents go above the arrow; structures outside the scheme stay free") {
    Document d = load("reaction-with-boc.cdxml");
    REQUIRE(d.molecules.size() == 4);
    REQUIRE(d.schemes.size() == 1);
    const Step& st = d.schemes[0].steps[0];
    CHECK(st.reactants.size() == 1);
    CHECK(st.products.size() == 1);
    REQUIRE(st.agents.size() == 1);
    CHECK(chem::smiles(*d.molecule(st.agents[0])) == "C1CCC1");
    int inScheme = int(st.reactants.size() + st.agents.size() + st.products.size());
    CHECK(inScheme == 3);
}

TEST_CASE("ChemDraw: unreadable data reports an error") {
    QString err;
    CHECK_FALSE(io::chemDrawDocument("not a chemdraw file", &err).has_value());
    CHECK_FALSE(err.isEmpty());
    err.clear();
    CHECK_FALSE(io::loadChemDraw(fixture("missing.cdxml"), &err).has_value());
    CHECK_FALSE(err.isEmpty());
    CHECK(io::isChemDrawPath("a/B.CDX"));
    CHECK(io::isChemDrawPath("x.cdxml"));
    CHECK_FALSE(io::isChemDrawPath("x.cdxm"));
}

TEST_CASE("ChemDraw: importing into a drawing brings the scheme along, undoably") {
    testApp();
    Canvas c;
    c.resize(800, 600);
    REQUIRE(c.doc().molecules.empty());
    c.insertSmiles("CCO", QPointF(0, -10));
    Document src = load("rxn1.cdxml");
    c.insertDocument(src, QPointF(5, 5), "Import", true);
    const Document& d = c.doc();
    CHECK(d.molecules.size() == 4);
    CHECK(d.arrows.size() == 1);
    REQUIRE(d.schemes.size() == 1);
    const Step& st = d.schemes[0].steps[0];
    CHECK(st.reactants.size() == 2);
    CHECK(st.products.size() == 1);
    CHECK(d.arrow(st.arrow) != nullptr);
    for (const auto& id : st.reactants + st.products) CHECK(d.molecule(id) != nullptr);
    // Ids are fresh: nothing collides with the ethanol already there.
    QSet<QString> ids;
    for (const auto& m : d.molecules) {
        CHECK(!ids.contains(m.id));
        ids.insert(m.id);
        for (const auto& a : m.atoms) { CHECK(!ids.contains(a.id)); ids.insert(a.id); }
    }
    c.undoStack()->undo();
    CHECK(c.doc().molecules.size() == 1);
    CHECK(c.doc().schemes.empty());
}
