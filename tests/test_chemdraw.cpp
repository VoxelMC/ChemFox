#include "core/chem/Chem.h"
#include "core/model/Geometry.h"
#include "editor/Canvas.h"
#include "io/Cdx.h"
#include "io/ChemDraw.h"

#include "render/Renderer.h"
#include "style/Style.h"

#include "app.h"

#include <QFile>
#include <QLineF>
#include <QtEndian>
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
    // The drawing as a whole (structures, arrows, text) is centred on the origin.
    QRectF all;
    for (const auto& m : d.molecules) all |= m.bounds();
    for (const auto& ar : d.arrows) all |= QRectF(ar.tail(), ar.head()).normalized();
    for (const auto& t : d.texts) all |= QRectF(t.x, t.y, 0.01, 0.01);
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
    // Cyclopropane is drawn above the arrow and cyclobutane below: both are reagents.
    REQUIRE(st.agents.size() == 2);
    QStringList agents{chem::smiles(*d.molecule(st.agents[0])), chem::smiles(*d.molecule(st.agents[1]))};
    agents.sort();
    CHECK(agents == QStringList{"C1CC1", "C1CCC1"});
    // The step uses the arrow drawn in the file.
    REQUIRE(d.arrows.size() == 1);
    CHECK(st.arrow == d.arrows[0].id);
}

TEST_CASE("ChemDraw: arrows, arrow labels, captions, arcs and branching steps") {
    testApp();  // captions are measured with ChemFox's fonts
    Document d = load("scheme-drawing.cdxml");
    // Propane, butane and ethanol; "ENZ" (which ChemDraw would read as a generic nickname) is not a molecule.
    REQUIRE(d.molecules.size() == 3);
    QHash<QString, const Molecule*> bySmiles;
    for (const auto& m : d.molecules) bySmiles[chem::smiles(m)] = &m;
    REQUIRE((bySmiles.contains("CCC") && bySmiles.contains("CCCC") && bySmiles.contains("CCO")));
    const Molecule *propane = bySmiles["CCC"], *butane = bySmiles["CCCC"], *ethanol = bySmiles["CCO"];

    // Both straight arrows exactly where ChemDraw drew them, in bond units (30 pt bonds).
    REQUIRE(d.arrows.size() == 2);
    const Arrow* across = nullptr;
    for (const auto& a : d.arrows)
        if (std::abs(a.y1 - a.y2) < 1e-6) across = &a;
    REQUIRE(across);
    double right = -1e9;
    for (const auto& a : propane->atoms) right = std::max(right, a.x);
    CHECK(across->x1 - right == Approx(20.0 / 30).margin(1e-3));
    CHECK(across->x2 - across->x1 == Approx(80.0 / 30).margin(1e-3));
    CHECK(across->kind == ArrowKind::Forward);
    // The label above it in the file becomes the arrow's own text, bold as it was.
    CHECK(across->above == "**ENZ**");

    // The scheme branches: propane is the reactant of both steps.
    REQUIRE(d.schemes.size() == 1);
    REQUIRE(d.schemes[0].steps.size() == 2);
    const Step &s1 = d.schemes[0].steps[0], &s2 = d.schemes[0].steps[1];
    CHECK(s1.reactants == QStringList{propane->id});
    CHECK(s1.products == QStringList{butane->id});
    CHECK(s1.arrow == across->id);  // named in the file by the older <graphic> standing in for the arrow
    CHECK(s2.reactants == QStringList{propane->id});
    CHECK(s2.products == QStringList{ethanol->id});
    CHECK(s2.arrow != s1.arrow);

    // The bold centred caption, centred under propane as in ChemDraw.
    REQUIRE(d.texts.size() == 1);
    const TextBox& t = d.texts[0];
    CHECK(t.text == "**Propane**");
    CHECK(t.align == "center");
    Renderer r(styles::resolveNamed(d.styleName));
    const QRectF tr = r.textRect(t);
    const double cx = t.x + r.toModel({tr.width(), 0}).x() / 2;
    CHECK(cx == Approx(propane->bounds().center().x()).margin(0.05));
    CHECK(t.y > propane->bounds().bottom());

    // The 90° arc: a curved arrow with free ends, a fishhook, bulging away from its centre.
    REQUIRE(d.curved.size() == 1);
    const CurvedArrow& c = d.curved[0];
    CHECK_FALSE(c.from.attached());
    CHECK(c.half);
    CHECK(c.manual);
    CHECK(std::abs(c.bulge) == Approx((1 - std::sqrt(0.5)) / (2 * std::sqrt(0.5))).margin(1e-3));
    CHECK(geom::len(c.to.pos() - c.from.pos()) == Approx(std::sqrt(2.0)).margin(1e-3));
}

namespace {

// A minimal CDX writer for the binary reader's test: objects, properties, and the end-of-object tag.
struct CdxWriter {
    QByteArray b = QByteArray("VjCD0100\x04\x03\x02\x01", 12) + QByteArray(10, '\0');
    void u16(quint16 v) { char c[2]; qToLittleEndian(v, c); b.append(c, 2); }
    void u32(quint32 v) { char c[4]; qToLittleEndian(v, c); b.append(c, 4); }
    void begin(quint16 tag, quint32 id) { u16(tag); u32(id); }
    void end() { u16(0); }
    void prop(quint16 tag, const QByteArray& v) { u16(tag); u16(quint16(v.size())); b.append(v); }
    static QByteArray i32s(std::initializer_list<double> pts) {
        QByteArray v;
        for (double p : pts) { char c[4]; qToLittleEndian(qint32(std::lround(p * 65536)), c); v.append(c, 4); }
        return v;
    }
    static QByteArray int16(qint16 x) { char c[2]; qToLittleEndian(x, c); return QByteArray(c, 2); }
    static QByteArray ids(std::initializer_list<quint32> l) {
        QByteArray v;
        for (quint32 x : l) { char c[4]; qToLittleEndian(x, c); v.append(c, 4); }
        return v;
    }
    static QByteArray text(const QByteArray& s, quint16 face) {  // one style run
        QByteArray v = int16(1);
        for (qint16 x : {qint16(0), qint16(3), qint16(face), qint16(200), qint16(3)}) v += int16(x);
        return v + s;
    }
};

}  // namespace

TEST_CASE("ChemDraw: the binary CDX drawing layer reads like CDXML") {
    CdxWriter w;
    w.begin(0x8000, 0);                       // document
    w.prop(0x0805, CdxWriter::i32s({30}));    // BondLength
    w.prop(0x080B, CdxWriter::int16(3) + CdxWriter::int16(0) + CdxWriter::int16(240) + CdxWriter::int16(0));  // captions 12 pt
    w.begin(0x8001, 1);                       // page
    w.begin(0x8003, 10);                      // fragment: one node with a label
    w.begin(0x8004, 11);
    w.prop(0x0200, CdxWriter::i32s({90, 135}));  // 2DPosition: y then x
    w.prop(0x0400, CdxWriter::int16(7));         // GenericNickname
    w.begin(0x8006, 12);
    w.prop(0x0204, CdxWriter::i32s({84, 130, 92, 152}));  // BoundingBox: top left bottom right
    w.prop(0x0700, CdxWriter::text("ENZ", 1));
    w.end();
    w.end();
    w.end();
    w.begin(0x8006, 60);                      // a caption
    w.prop(0x0200, CdxWriter::i32s({130, 50}));
    w.prop(0x0204, CdxWriter::i32s({121, 30, 131, 70}));
    w.prop(0x0709, CdxWriter::text("Caf\xc3\xa9\rline 2", 1));  // UTF-8, two lines
    w.prop(0x080C, QByteArray(1, '\x01'));                        // centred
    w.end();
    w.begin(0x8021, 70);                      // arrow
    w.prop(0x0207, CdxWriter::i32s({180, 100, 0}));
    w.prop(0x0208, CdxWriter::i32s({100, 100, 0}));
    w.prop(0x0A35, CdxWriter::int16(2));      // full head
    w.prop(0x0A33, CdxWriter::int16(300));    // double shaft...
    w.prop(0x0A36, CdxWriter::int16(3));      // ...with half heads: equilibrium
    w.end();
    w.begin(0x8007, 71);                      // the older graphic for the same arrow
    w.prop(0x0204, CdxWriter::i32s({100, 180, 100, 100}));
    w.prop(0x0A00, CdxWriter::int16(1));
    w.prop(0x0A02, CdxWriter::int16(8));
    w.end();
    w.begin(0x800d, 80);
    w.begin(0x800e, 81);
    w.prop(0x0C01, CdxWriter::ids({10}));
    w.prop(0x0C02, CdxWriter::ids({60}));
    w.prop(0x0C04, CdxWriter::ids({71}));
    w.prop(0x0C05, CdxWriter::ids({10}));
    w.end();
    w.end();
    w.end();  // page
    w.end();  // document

    QString err;
    auto dr = io::cdx::parseDrawing(w.b, &err);
    INFO(err.toStdString());
    REQUIRE(dr.has_value());
    CHECK(dr->bondLength == Approx(30));
    CHECK(dr->captionSize == Approx(12));
    CHECK(dr->nodes.value(11) == QPointF(135, 90));
    REQUIRE(dr->labelFragments.contains(10));
    CHECK(dr->labelFragments[10].text == "ENZ");
    CHECK(dr->labelFragments[10].bold);
    CHECK(dr->labelFragments[10].box == QRectF(QPointF(130, 84), QPointF(152, 92)));
    REQUIRE(dr->texts.size() == 1);
    CHECK(dr->texts[0].text == QString::fromUtf8("Caf\xc3\xa9\nline 2"));
    CHECK(dr->texts[0].align == "center");
    CHECK(dr->texts[0].bold);
    CHECK(dr->texts[0].size == Approx(10));  // the run's 200 twentieths of a point
    REQUIRE(dr->arrows.size() == 1);  // the graphic is the same arrow
    const auto& a = dr->arrows[0];
    CHECK(a.head == QPointF(180, 100));
    CHECK(a.tail == QPointF(100, 100));
    CHECK(a.shaftSpacing == 300);
    CHECK(a.tailPos == "HalfLeft");
    CHECK(dr->arrowIndex(71) == 0);
    REQUIRE(dr->schemes.size() == 1);
    CHECK(dr->schemes[0][0].reactants == std::vector<quint32>{10});
    CHECK(dr->schemes[0][0].above == std::vector<quint32>{10});

    // Truncated data keeps what was read instead of failing.
    CHECK(io::cdx::parseDrawing(w.b.left(w.b.size() - 20)).has_value());
    CHECK_FALSE(io::cdx::parseDrawing("VjCD0100").has_value());
}

TEST_CASE("ChemDraw: a real ChemDraw 18 file (binary CDX, branching biosynthesis schemes)") {
    if (!chem::canReadCdx()) SKIP("this RDKit was built without the ChemDraw CDX parser");
    testApp();
    Document d = load("mdrs.cdx");
    // 15 structures. The enzyme labels (STR, SGD, MDR), which ChemDraw tried to read as atoms, are not structures.
    CHECK(d.molecules.size() == 15);
    for (const auto& m : d.molecules)
        for (const auto& a : m.atoms) CHECK((a.label != "R" && a.isotope == 0));
    // Every arrow drawn in the file, the labels ChemDraw placed above or below them as their text.
    REQUIRE(d.arrows.size() == 11);
    QStringList labels;
    for (const auto& a : d.arrows) labels << a.above << a.below;
    labels.removeAll(QString());
    labels.sort();
    CHECK(labels == QStringList{"**MDR**", "**MDR**", "**MDR**", "**MDR**", "**MDR**", "**SGD**", "**STR**", "**STR**"});
    // Three schemes. In the first, strictosidine aglycone starts three reactions (to camptothecin, tabersonine and,
    // with no product drawn, a box of text), so it is the reactant of each step that has a product.
    REQUIRE(d.schemes.size() == 3);
    CHECK(d.schemes[0].steps.size() == 4);
    CHECK(d.schemes[1].steps.size() == 4);
    CHECK(d.schemes[2].steps.size() == 1);
    QHash<QString, int> asReactant;
    for (const auto& st : d.schemes[0].steps)
        for (const auto& id : st.reactants) ++asReactant[id];
    QString aglycone;
    for (const auto& m : d.molecules)
        if (chem::smiles(m) == "C=C[C@H]1[C@H](O)OC=C(C(=O)OC)[C@H]1C[C@@H]1NCCc2c1[nH]c1ccccc21" && asReactant.value(m.id) > 0)
            aglycone = m.id;
    CHECK(asReactant.value(aglycone) == 2);
    // Tryptamine + secologanin in the first step, left to right, so ChemFox's "+" falls between them.
    const Step& first = d.schemes[0].steps[0];
    REQUIRE(first.reactants.size() == 2);
    CHECK(chem::smiles(*d.molecule(first.reactants[0])) == "NCCc1c[nH]c2ccccc12");
    CHECK(d.molecule(first.reactants[0])->bounds().right() < d.molecule(first.reactants[1])->bounds().left());
    // Captions, bold as drawn, with ChemDraw's line break and no stray spaces inside the markup.
    QStringList texts;
    for (const auto& t : d.texts) texts << t.text;
    CHECK(texts.contains("**Ajmalicine**"));
    CHECK(texts.contains("**Strictosidine**\n**Aglycone**"));
    CHECK(texts.contains("Products of Medium-chain\nDehydrogenase/Reductases"));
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
