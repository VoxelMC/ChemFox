#include "core/chem/Chem.h"
#include "core/commands/Edits.h"
#include "core/model/Geometry.h"
#include "core/model/Labels.h"
#include "editor/Templates.h"
#include "io/Emf.h"
#include "io/Export.h"

#include <QDir>
#include <QFile>
#include <QMap>
#include <QRegularExpression>
#include <climits>
#include "io/Native.h"
#include "render/Layout.h"
#include "style/Style.h"
#include "warnings/Warnings.h"

#include "app.h"
#include "app/Updates.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using namespace cd;
using Catch::Approx;

namespace {

Molecule fromSmiles(const char* s) {
    auto m = chem::fromSmiles(s);
    REQUIRE(m.has_value());
    return *m;
}

// The polygons and polylines an SVG export draws, as point lists in the SVG's own units.
struct SvgShapes {
    std::vector<std::vector<QPointF>> polygons, lines;
};
SvgShapes svgShapes(const QByteArray& svg) {
    SvgShapes out;
    static const QRegularExpression re(R"re(<(polygon|polyline)[^>]*points="([^"]*)")re");
    for (auto it = re.globalMatch(QString::fromUtf8(svg)); it.hasNext();) {
        auto mt = it.next();
        std::vector<QPointF> pts;
        for (const auto& xy : mt.captured(2).split(' ', Qt::SkipEmptyParts)) {
            const auto c = xy.split(',');
            if (c.size() == 2) pts.emplace_back(c[0].toDouble(), c[1].toDouble());
        }
        (mt.captured(1) == "polygon" ? out.polygons : out.lines).push_back(pts);
    }
    return out;
}

// Distance from p to the infinite line through a and b.
double distToLine(QPointF p, QPointF a, QPointF b) {
    return std::abs(geom::cross(b - a, p - a)) / geom::len(b - a);
}

}  // namespace

TEST_CASE("labels tokenise, flip and subscript") {
    CHECK(labels::tokens("CO2Et") == QStringList{"C", "O2", "Et"});
    CHECK(labels::flipped("CO2Et") == "EtO2C");
    CHECK(labels::flipped("NHBoc") == "BocHN");
    CHECK(labels::flipped("OMe") == "MeO");
    CHECK(labels::canonical("MeO") == "OMe");
    CHECK(labels::canonical("EtO2C") == "CO2Et");
    auto counts = labels::parseCondensed("N(CH3)2");
    CHECK(counts["C"] == 2);
    CHECK(counts["H"] == 6);
    CHECK(counts["N"] == 1);

    auto runs = labels::formulaRuns("NaOH, H2O");
    QString subs;
    for (auto& r : runs) if (r.script == Script::Sub) subs += r.text;
    CHECK(subs == "2");
    runs = labels::formulaRuns("rt, 2 h");
    for (auto& r : runs) CHECK(r.script == Script::Normal);
    runs = labels::formulaRuns("Pd(PPh3)4");
    subs.clear();
    for (auto& r : runs) if (r.script == Script::Sub) subs += r.text;
    CHECK(subs == "34");
}

TEST_CASE("style language: inheritance, units, unknown settings") {
    Style acs = styles::resolveNamed("acs");
    CHECK(acs.bondLength == Approx(14.4));
    CHECK(acs.lineWidth == Approx(0.6));
    CHECK(acs.boldWidth == Approx(2.0));
    CHECK(acs.bondSpacing == Approx(0.18));
    CHECK(acs.margin == Approx(1.6));
    CHECK(acs.hashSpacing == Approx(2.5));
    CHECK(acs.font == "Arial");
    CHECK(acs.fontSize == Approx(10));

    std::vector<StyleIssue> issues;
    Style s = styles::resolve("style \"mine\" based on acs\n  bond length: 5 mm\n  sparkle: yes\n  arrows\n    head: open\n  text size: large\n",
                              &issues);
    CHECK(s.name == "mine");
    CHECK(s.bondLength == Approx(5 * 72 / 25.4));
    CHECK(s.lineWidth == Approx(0.6));  // inherited
    CHECK_FALSE(s.arrowHeadFilled);
    CHECK(s.fontSize == Approx(14));
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].line == 3);

    // Built-in styles load cleanly (hex colours are not comments).
    for (const auto& name : styles::builtinNames()) {
        std::vector<StyleIssue> none;
        styles::resolveNamed(name, &none);
        CHECK(none.empty());
    }
    CHECK(styles::resolveNamed("default").formedBonds == QColor("#1f9d55"));

    Style slides = styles::resolveNamed("slides");
    CHECK(slides.fontSize == Approx(16));
    CHECK(slides.lineWidth == Approx(1.6));
}

TEST_CASE("chemistry: formula, mass, SMILES") {
    Molecule aspirin = fromSmiles("CC(=O)Oc1ccccc1C(=O)O");
    auto info = chem::info(aspirin);
    REQUIRE(info.ok);
    CHECK(info.formula == "C9H8O4");
    CHECK(info.mw == Approx(180.159).epsilon(0.001));
    CHECK(info.exactMass == Approx(180.0423).epsilon(0.0001));
    CHECK(info.inchiKey == "BSYNRYMUTXBXSQ-UHFFFAOYSA-N");
    // Imported structures are Kekulé with 2D coordinates around bond length 1.
    int doubles = 0;
    for (auto& b : aspirin.bonds) doubles += b.order == 2;
    CHECK(doubles == 5);
}

TEST_CASE("chemistry: labels count toward the formula") {
    Document d;
    edits::placeRing(d, {0, 0}, 6, true);
    QString atom = d.molecules[0].atoms[0].id;
    QString sub = edits::growBond(d, atom, 1);
    edits::setLabel(d, sub, "OMe");
    auto info = chem::info(d.molecules[0]);
    CHECK(info.formula == "C7H8O");  // anisole
    CHECK(info.smiles == "COc1ccccc1");
}

TEST_CASE("warnings: valence, overlap, unbalanced, silencing") {
    Document d;
    QString c = edits::addAtom(d, {0, 0});
    for (int i = 0; i < 5; ++i) edits::bondToPoint(d, c, QPointF(std::cos(i * 1.25), std::sin(i * 1.25)), 1);
    QHash<QString, chem::Analysis> an;
    for (auto& m : d.molecules) an[m.id] = chem::analyze(m);
    auto ws = warnings::check(d, an, {});
    bool w101 = false;
    for (auto& w : ws) w101 |= w.code == "W101" && w.subId == c;
    CHECK(w101);

    d.suppressedCodes.insert("W101");
    auto active = warnings::active(ws, d, {});
    for (auto& w : active) CHECK(w.code != "W101");
}

TEST_CASE("edits: rings, fusion, chains, delete") {
    Document d;
    edits::placeRing(d, {0, 0}, 6, true);
    REQUIRE(d.molecules.size() == 1);
    Molecule& m = d.molecules[0];
    int doubles = 0;
    for (auto& b : m.bonds) doubles += b.order == 2;
    CHECK(doubles == 3);
    // Fuse a second benzene onto a single bond -> naphthalene.
    QString single;
    for (auto& b : m.bonds) if (b.order == 1) { single = b.id; break; }
    edits::fuseRing(d, single, 6, true);
    REQUIRE(d.molecules.size() == 1);
    CHECK(d.molecules[0].atoms.size() == 10);
    CHECK(d.molecules[0].bonds.size() == 11);
    CHECK(chem::info(d.molecules[0]).formula == "C10H8");

    Document c;
    edits::addChain(c, std::nullopt, {0, 0}, {4.4, 0}, true);
    REQUIRE(c.molecules.size() == 1);
    CHECK(c.molecules[0].atoms.size() == 6);
    for (auto& b : c.molecules[0].bonds) {
        double l = geom::len(c.molecules[0].atom(b.a)->pos() - c.molecules[0].atom(b.b)->pos());
        CHECK(l == Approx(1.0).epsilon(0.001));
    }
    // Deleting a middle bond splits the chain into two molecules.
    edits::remove(c, c.molecules[0].bonds[2].id);
    CHECK(c.molecules.size() == 2);
}

TEST_CASE("native JSON round trip keeps everything") {
    Document d;
    edits::placeRing(d, {0, 0}, 6, true);
    edits::addArrow(d, {3, 0});
    d.arrows[0].above = "NaOH, H2O";
    d.arrows[0].below = "rt, 2 h";
    d.molecules[0].number = "3a";
    d.molecules[0].numberManual = true;
    d.suppressedCodes.insert("W201");
    d.styleName = "acs";
    QByteArray json = io::toJson(d);
    auto back = io::fromJson(json);
    REQUIRE(back.has_value());
    CHECK(back->molecules.size() == 1);
    CHECK(back->molecules[0].bonds.size() == 6);
    CHECK(back->molecules[0].number == "3a");
    CHECK(back->arrows[0].above == "NaOH, H2O");
    CHECK(back->suppressedCodes.contains("W201"));
    CHECK(back->styleName == "acs");
    CHECK(json.contains("\"smiles\": \"c1ccccc1\""));

    // Files from the future are refused, not misread.
    QByteArray future = json;
    future.replace("\"version\": 1", "\"version\": 99");
    CHECK_FALSE(io::fromJson(future).has_value());
}

TEST_CASE("SVG export embeds the document; scheme layout and numbering") {
    testApp();
    Document d;
    auto ins = edits::insertMolecules(d, {fromSmiles("CC(=O)O"), fromSmiles("OCC")}, {0, 0});
    edits::insertMolecules(d, {fromSmiles("CCOC(C)=O")}, {12, 0});
    edits::addArrow(d, {6, 0}, 3);
    d.arrows[0].above = "H2SO4";
    edits::buildScheme(d);
    REQUIRE(d.schemes.size() == 1);
    REQUIRE(d.schemes[0].steps.size() == 1);
    CHECK(d.schemes[0].steps[0].reactants.size() == 2);
    CHECK(d.schemes[0].steps[0].products.size() == 1);
    CHECK(d.molecule(ins[0])->number == "1");

    Style style = styles::resolveNamed("default");
    Renderer r(style);
    ChemOverlay ov;
    layout::layoutSchemes(d, r, ov);
    // Arrow sits between reactants and product after layout.
    double arrowX = d.arrows[0].x1;
    for (auto& id : d.schemes[0].steps[0].reactants) CHECK(d.molecule(id)->center().x() < arrowX);
    CHECK(d.molecule(d.schemes[0].steps[0].products[0])->center().x() > d.arrows[0].x2);

    QByteArray svg = io::svgBytes(d, r, ov);
    CHECK(svg.contains("<metadata>"));
    auto back = io::documentFromSvg(svg);
    REQUIRE(back.has_value());
    CHECK(back->molecules.size() == 3);
    CHECK(back->schemes.size() == 1);

    QImage img = io::renderImage(d, r, ov, 150);
    CHECK(img.width() > 100);

    if (io::emfSupported()) {
        QString path = QDir::temp().filePath("chemfox_test.emf");
        QFile::remove(path);
        REQUIRE(io::exportEmf(path, d, r, ov));
        QFile f(path);
        REQUIRE(f.open(QIODevice::ReadOnly));
        QByteArray head = f.read(44);
        CHECK(f.size() > 2000);
        CHECK(head.mid(40, 4) == QByteArray(" EMF"));  // EMR_HEADER signature
    }
}

TEST_CASE("stereo survives clean; E/Z reaches SMILES and InChI") {
    // trans- and cis-resveratrol
    const char* trans = "Oc1ccc(/C=C/c2cc(O)cc(O)c2)cc1";
    const char* cis = "Oc1ccc(/C=C\\c2cc(O)cc(O)c2)cc1";
    Molecule t = fromSmiles(trans), z = fromSmiles(cis);
    QString canonTrans = chem::smiles(t), canonCis = chem::smiles(z);
    CHECK(canonTrans.contains('/'));
    CHECK(canonTrans != canonCis);
    CHECK(chem::info(t).inchiKey == "LUKBXSAWLPMMSZ-OWOJBTEDSA-N");  // (E)-resveratrol

    for (int i = 0; i < 3; ++i) {
        REQUIRE(chem::cleanup(t));
        REQUIRE(chem::cleanup(z));
    }
    CHECK(chem::smiles(t) == canonTrans);
    CHECK(chem::smiles(z) == canonCis);

    // R/S survives too: wedges are re-derived for the new coordinates.
    Molecule ala = fromSmiles("C[C@@H](C(=O)O)N");
    QString before = chem::smiles(ala);
    for (auto& a : ala.atoms) { a.x = -a.x; }  // mirror the drawing and its wedges...
    for (auto& b : ala.bonds)
        if (b.stereo == BondStereo::Wedge) b.stereo = BondStereo::Hash;
        else if (b.stereo == BondStereo::Hash) b.stereo = BondStereo::Wedge;
    CHECK(chem::smiles(ala) == before);  // ...which is the same molecule
    REQUIRE(chem::cleanup(ala));
    CHECK(chem::smiles(ala) == before);
}

TEST_CASE("chain double bonds sit beside the bond, terminal ones are centred") {
    Molecule stilbene = fromSmiles("c1ccccc1/C=C/c1ccccc1");
    for (auto& b : stilbene.bonds) {
        if (b.order != 2 || !geom::smallestRing(stilbene, b).isEmpty()) continue;
        CHECK(geom::doubleBondSide(stilbene, b) != 0);  // trans alkene: offset, not centred
    }
    Molecule acetone = fromSmiles("CC(C)=O");
    for (auto& b : acetone.bonds)
        if (b.order == 2) CHECK(geom::doubleBondSide(acetone, b) == 0);
}

TEST_CASE("markup: bold names, italic prefixes, formulas left alone where they aren't") {
    auto runs = labels::markupRuns("*trans*-cinnamic acid");
    REQUIRE(runs.size() >= 2);
    CHECK(runs[0].text == "trans");
    CHECK(runs[0].italic);
    CHECK_FALSE(runs[1].italic);
    // Bold text (enzyme names) is never subscripted; long numbers aren't formula counts.
    for (auto& r : labels::markupRuns("**C4H**")) CHECK(r.script == Script::Normal);
    for (auto& r : labels::markupRuns("cytochrome P450")) CHECK(r.script == Script::Normal);
    bool sub = false;
    for (auto& r : labels::markupRuns("O2, NADPH")) sub |= r.script == Script::Sub;
    CHECK(sub);
    // A lone asterisk stays literal.
    QString all;
    for (auto& r : labels::markupRuns("3 * 2")) all += r.text;
    CHECK(all == "3 * 2");
    // Formula parsing turned off: digits stay as typed, markup still applies.
    QString plain;
    for (auto& r : labels::markupRuns("CYP3A4, O2", false)) {
        CHECK(r.script == Script::Normal);
        plain += r.text;
    }
    CHECK(plain == "CYP3A4, O2");
    auto off = labels::markupRuns("*cis*-CuH2", false);
    REQUIRE(off.size() >= 2);
    CHECK(off[0].italic);
    CHECK(off[0].text == "cis");
}

TEST_CASE("figure features round-trip: bent arrows, colours, text size, CXSMILES labels") {
    Document d;
    QString id = edits::addArrow(d, {0, 0}, 3);
    d.arrow(id)->via = {QPointF(0, 2), QPointF(4, 2)};
    d.arrow(id)->color = "#2e7d4f";
    QString t = edits::addText(d, {1, 1}, "**HEADER**");
    d.text(t)->size = 8;
    d.text(t)->color = "#555555";
    auto back = io::fromJson(io::toJson(d));
    REQUIRE(back);
    CHECK(back->arrows[0].via.size() == 2);
    CHECK(back->arrows[0].via[1] == QPointF(4, 2));
    CHECK(back->arrows[0].color == "#2e7d4f");
    CHECK(back->texts[0].size == 8);
    CHECK(back->texts[0].color == "#555555");

    // "*" with a CXSMILES label becomes an abbreviation, and CoA counts toward the formula.
    auto m = chem::fromSmiles("*SC(=O)C |$CoA;;;;$|");
    REQUIRE(m);
    bool coa = false;
    for (auto& a : m->atoms) coa |= a.label == "CoA";
    CHECK(coa);
    CHECK(chem::info(*m).formula == "C23H38N7O17P3S");  // acetyl-CoA
}

TEST_CASE("the resveratrol sample loads as placed (it is a working file, so contents may change)") {
    QString path = QStringLiteral(CHEMFOX_SOURCE_DIR) + "/samples/resveratrol_biosynthesis.cmfx";
    auto d = io::loadFile(path);
    REQUIRE(d);
    CHECK_FALSE(d->needsLayout);
    CHECK(d->molecules.size() >= 7);
    bool bent = false;
    for (auto& a : d->arrows) bent |= !a.via.empty();
    CHECK(bent);
}

TEST_CASE("flip, rotate, expand and collapse labels") {
    Document d;
    auto ids = edits::insertMolecules(d, {fromSmiles("C[C@@H](C(=O)O)N")}, {0, 0});
    QString before = chem::smiles(*d.molecule(ids[0]));
    QSet<QString> set{ids[0]};
    edits::transformObjects(d, set, -1, 0, 0, 1);  // flip horizontal
    CHECK(chem::smiles(*d.molecule(ids[0])) == before);  // same enantiomer: wedges swapped
    edits::transformObjects(d, set, 0, -1, 1, 0);  // rotate 90°
    CHECK(chem::smiles(*d.molecule(ids[0])) == before);

    // OMe on benzene: expand to O-CH3 and collapse back.
    Document e;
    edits::placeRing(e, {0, 0}, 6, true);
    QString tip = edits::growBond(e, e.molecules[0].atoms[0].id, 1);
    edits::setLabel(e, tip, "OMe");
    QString formula = chem::info(e.molecules[0]).formula;
    REQUIRE(chem::expandLabel(e, tip));
    const Molecule& m = e.molecules[0];
    CHECK(m.atoms.size() == 8);
    CHECK(m.groups.size() == 1);
    CHECK(m.atom(tip)->label.isEmpty());
    CHECK(m.atom(tip)->el == "O");
    CHECK(chem::info(m).formula == formula);
    // The new methyl carbon sits one bond away from the oxygen.
    for (const auto& id : m.groups[0].atoms)
        if (id != tip) CHECK(std::abs(geom::len(m.atom(id)->pos() - m.atom(tip)->pos()) - 1.0) < 0.05);
    // Survives a save.
    auto back = io::fromJson(io::toJson(e));
    REQUIRE(back);
    CHECK(back->molecules[0].groups.size() == 1);
    edits::contractGroup(e, m.id, tip);
    CHECK(e.molecules[0].atoms.size() == 7);
    CHECK(e.molecules[0].atom(tip)->label == "OMe");
    CHECK(e.molecules[0].groups.empty());
    CHECK(chem::info(e.molecules[0]).formula == formula);
}

TEST_CASE("1 on a wedge gives a plain single bond; bent arrows stay out of Arrange") {
    Document d;
    QString a = edits::addAtom(d, {0, 0});
    edits::growBond(d, a, 1);
    QString b = d.molecules[0].bonds[0].id;
    edits::setStereo(d, b, BondStereo::Wedge);
    edits::setBondOrder(d, b, 1);
    CHECK(d.molecules[0].bond(b)->stereo == BondStereo::None);

    QString bent = edits::addArrow(d, {5, 0}, 3);
    d.arrow(bent)->via = {QPointF(5, 3)};
    edits::buildScheme(d);
    CHECK(d.schemes.empty());
    CHECK(d.arrow(bent)->via.size() == 1);
}

TEST_CASE("CIP labels match known configurations") {
    auto cipOf = [](const char* smi) {
        Molecule m = fromSmiles(smi);
        QStringList codes;
        auto an = chem::analyze(m);
        for (auto& a : m.atoms) if (an.cip.contains(a.id)) codes << an.cip[a.id];
        for (auto& b : m.bonds) if (an.cip.contains(b.id)) codes << an.cip[b.id];
        codes.sort();
        return codes;
    };
    CHECK(cipOf("N[C@@H](C)C(=O)O") == QStringList{"S"});           // L-alanine
    CHECK(cipOf("N[C@@H](CS)C(=O)O") == QStringList{"R"});          // L-cysteine is R
    CHECK(cipOf("C[C@@H](O)[C@H](N)C(=O)O") == QStringList{"R", "S"});  // L-threonine (2S,3R)
    CHECK(cipOf("Oc1ccc(/C=C/c2cc(O)cc(O)c2)cc1") == QStringList{"E"});
    CHECK(cipOf("Oc1ccc(/C=C\\c2cc(O)cc(O)c2)cc1") == QStringList{"Z"});
}

TEST_CASE("every template parses, and amino acids are L") {
    for (const auto& group : templates::all())
        for (const auto& t : group.items) {
            INFO(t.name.toStdString());
            auto m = chem::fromSmiles(t.smiles);
            REQUIRE(m);
            CHECK(!chem::info(*m).formula.isEmpty());
            if (group.name.startsWith("Amino") && !t.name.startsWith("Glycine")) {
                // L-amino acids are S at the alpha carbon, except cysteine (R).
                Molecule mm = *m;
                auto an = chem::analyze(mm);
                QStringList codes;
                for (auto& a : mm.atoms) if (an.cip.contains(a.id)) codes << an.cip[a.id];
                CHECK(codes.contains(t.name.startsWith("Cysteine") ? "R" : "S"));
            }
        }
}

TEST_CASE("arrow head and line styles round-trip") {
    Document d;
    QString id = edits::addArrow(d, {0, 0}, 3);
    Arrow* a = d.arrow(id);
    a->headStyle = "half";
    a->bothHeads = true;
    a->line = "dotted";
    a->widthScale = 1.8;
    a->plainText = true;
    d.molecules.push_back(fromSmiles("CC"));
    d.molecules.back().id = "mx";
    d.molecules.back().showStereo = true;
    d.molecules.back().showCarbons = true;
    auto back = io::fromJson(io::toJson(d));
    REQUIRE(back);
    CHECK(back->arrows[0].headStyle == "half");
    CHECK(back->arrows[0].bothHeads);
    CHECK(back->arrows[0].line == "dotted");
    CHECK(back->arrows[0].widthScale == 1.8);
    CHECK(back->arrows[0].plainText);
    CHECK(back->molecule("mx")->showStereo);
    CHECK(back->molecule("mx")->showCarbons);
}

TEST_CASE("arrange scheme keeps arrow directions and converging branches") {
    testApp();
    // Its own copy of the report figure (the sample file is a working file that gets edited):
    // horizontal PAL/C4H/4CL, TAL up into p-coumaric acid, STS down to resveratrol.
    // (Written with the pre-rename format id, so this also checks old files still open.)
    const char* figure = R"({"format":"chemdoc","version":1,"style":"acs","objects":[
      {"id":"m1","type":"molecule","number":"L-phenylalanine","numberManual":true,"smiles":"N[C@@H](Cc1ccccc1)C(=O)O","rotate":-30,"x":-1,"y":0.25},
      {"id":"m2","type":"molecule","number":"cinnamic acid","numberManual":true,"smiles":"OC(=O)/C=C/c1ccccc1","flip":true,"x":13.5,"y":0.3},
      {"id":"m3","type":"molecule","number":"p-coumaric acid","numberManual":true,"smiles":"OC(=O)/C=C/c1ccc(O)cc1","flip":true,"x":28,"y":0},
      {"id":"m4","type":"molecule","number":"p-coumaroyl-CoA","numberManual":true,"smiles":"*SC(=O)/C=C/c1ccc(O)cc1 |$CoA;;;;;;;;;;;;$|","flip":true,"x":43.5,"y":0},
      {"id":"m5","type":"molecule","number":"L-tyrosine","numberManual":true,"smiles":"N[C@@H](Cc1ccc(O)cc1)C(=O)O","rotate":-30,"x":28,"y":9},
      {"id":"m6","type":"molecule","number":"resveratrol","numberManual":true,"smiles":"Oc1ccc(/C=C/c2cc(O)cc(O)c2)cc1","flip":true,"x":43.5,"y":12.5},
      {"id":"r1","type":"arrow","x1":4.5,"y1":0,"x2":8.5,"y2":0,"above":"**PAL**","below":"− NH3"},
      {"id":"r2","type":"arrow","x1":18.5,"y1":0,"x2":22.5,"y2":0,"above":"**C4H**","below":"O2, NADPH"},
      {"id":"r3","type":"arrow","x1":33,"y1":0,"x2":37,"y2":0,"above":"**4CL**","below":"CoA, ATP"},
      {"id":"r4","type":"arrow","x1":28,"y1":7.2,"x2":28,"y2":3.4,"above":"**TAL**","below":"− NH3"},
      {"id":"r5","type":"arrow","x1":43.5,"y1":3,"x2":43.5,"y2":8,"above":"**STS**","below":"+ 3 malonyl-CoA"}]})";
    auto loaded = io::fromJson(QByteArray(figure));
    REQUIRE(loaded);
    Document d = *loaded;
    auto dirOf = [&](const QString& id) {
        const Arrow* a = d.arrow(id);
        return geom::unit(a->head() - a->tail());
    };
    std::map<QString, QPointF> before;
    for (auto& a : d.arrows) before[a.id] = dirOf(a.id);

    edits::buildScheme(d);
    REQUIRE(d.schemes.size() == 1);
    CHECK(d.schemes[0].steps.size() == 5);
    for (auto& st : d.schemes[0].steps) {
        INFO(st.arrow.toStdString());
        CHECK(st.reactants.size() == 1);
        CHECK(st.products.size() == 1);
    }
    // TAL (r4): L-tyrosine (m5) -> p-coumaric acid (m3), drawn vertically.
    for (auto& st : d.schemes[0].steps)
        if (st.arrow == "r4") { CHECK(st.reactants == QStringList{"m5"}); CHECK(st.products == QStringList{"m3"}); }

    Style style = styles::resolveNamed(d.styleName);
    Renderer r(style);
    ChemOverlay ov;
    for (auto& m : d.molecules) {
        auto an = chem::analyze(m);
        for (auto it = an.implicitH.begin(); it != an.implicitH.end(); ++it) ov.implicitH[it.key()] = it.value();
    }
    layout::layoutSchemes(d, r, ov);

    for (auto& a : d.arrows) {
        INFO(a.id.toStdString());
        QPointF now = dirOf(a.id);
        CHECK(geom::dot(now, before[a.id]) > 0.99);  // same direction as drawn
    }
    // Products ahead of their arrows, reactants behind, along the arrow's own direction.
    for (auto& st : d.schemes[0].steps) {
        const Arrow* a = d.arrow(st.arrow);
        QPointF dir = dirOf(st.arrow);
        INFO(st.arrow.toStdString());
        CHECK(geom::dot(d.molecule(st.products[0])->center() - a->head(), dir) > 0);
        CHECK(geom::dot(d.molecule(st.reactants[0])->center() - a->tail(), dir) < 0);
    }
    // Nothing overlaps.
    for (size_t i = 0; i < d.molecules.size(); ++i)
        for (size_t j = i + 1; j < d.molecules.size(); ++j) {
            QRectF a = r.moleculeRect(d.molecules[i], ov) | r.numberRect(d.molecules[i], ov);
            QRectF b = r.moleculeRect(d.molecules[j], ov) | r.numberRect(d.molecules[j], ov);
            INFO(d.molecules[i].id.toStdString() + " / " + d.molecules[j].id.toStdString());
            CHECK_FALSE(a.intersects(b));
        }
    QString dir = qEnvironmentVariable("CHEMFOX_SNAPSHOT");
    if (!dir.isEmpty()) io::renderImage(d, r, ov, 110).save(dir + "/arranged_report.png");
}

TEST_CASE("orthogonal arrange puts a scheme on a grid with direct, equal arrows") {
    testApp();
    // Four steps drawn loosely: one at about 35 degrees, one that doubles back, and text of very
    // different lengths, so nothing about the drawing is already square or evenly spaced.
    const char* figure = R"({"format":"chemdoc","version":1,"style":"acs","objects":[
      {"id":"m1","type":"molecule","smiles":"CCO","x":0,"y":0},
      {"id":"m2","type":"molecule","smiles":"CCCN","x":12,"y":8},
      {"id":"m3","type":"molecule","smiles":"CCCC(=O)O","x":26,"y":8},
      {"id":"m4","type":"molecule","smiles":"c1ccccc1C(=O)OCC","x":26,"y":20},
      {"id":"r1","type":"arrow","x1":4,"y1":1,"x2":9,"y2":4.5,"above":"NaOH","below":"reflux, 12 h, then a long note"},
      {"id":"r2","type":"arrow","x1":18,"y1":8,"x2":22,"y2":8,"above":"H2O"},
      {"id":"r3","type":"arrow","x1":28,"y1":12,"x2":28,"y2":17,"above":"PCC"}]})";
    auto loaded = io::fromJson(QByteArray(figure));
    REQUIRE(loaded);
    Style style = styles::resolveNamed(loaded->styleName);
    Renderer r(style);
    ChemOverlay ov;
    auto prepare = [&](Document& d) {
        for (auto& m : d.molecules) {
            auto an = chem::analyze(m);
            for (auto it = an.implicitH.begin(); it != an.implicitH.end(); ++it) ov.implicitH[it.key()] = it.value();
        }
        edits::buildScheme(d);
    };
    auto dirOf = [](const Document& d, const QString& id) {
        const Arrow* a = d.arrow(id);
        return geom::unit(a->head() - a->tail());
    };

    // As it stands, the diagonal step is tidied to the nearest 45 degrees and stays diagonal.
    Document diag = *loaded;
    prepare(diag);
    layout::layoutSchemes(diag, r, ov);
    QPointF d1 = dirOf(diag, "r1");
    CHECK(std::abs(d1.x()) > 0.5);
    CHECK(std::abs(d1.y()) > 0.5);

    Document grid = *loaded;
    prepare(grid);
    layout::layoutSchemes(grid, r, ov, nullptr, true);
    REQUIRE(grid.schemes.size() == 1);

    // Every leg of every arrow runs across or down the page, corners included.
    for (const auto& a : grid.arrows) {
        const auto path = a.path();
        for (size_t i = 1; i < path.size(); ++i) {
            QPointF v = path[i] - path[i - 1];
            INFO(a.id.toStdString() << " leg " << i);
            CHECK((std::abs(v.x()) < 1e-6 || std::abs(v.y()) < 1e-6));
        }
    }

    // Arrows along an axis all come out the same length, whatever their text.
    std::map<bool, double> length;
    for (const auto& st : grid.schemes[0].steps) {
        const Arrow* a = grid.arrow(st.arrow);
        REQUIRE(a);
        if (!a->via.empty()) continue;  // a step carrying the scheme to another row spans more
        const bool horizontal = std::abs(a->x2 - a->x1) > std::abs(a->y2 - a->y1);
        const double len = geom::len(a->head() - a->tail());
        INFO(st.arrow.toStdString());
        if (length.count(horizontal)) CHECK(len == Catch::Approx(length[horizontal]).epsilon(0.001));
        else length[horizontal] = len;
    }
    CHECK(length.size() == 2);  // the scheme has both a horizontal and a vertical step

    // Each step's structures sit on their arrow's own centre line, which is what makes it direct.
    for (const auto& st : grid.schemes[0].steps) {
        const Arrow* a = grid.arrow(st.arrow);
        if (!a->via.empty()) continue;
        const bool horizontal = std::abs(a->x2 - a->x1) > std::abs(a->y2 - a->y1);
        QPointF dir = dirOf(grid, st.arrow);
        for (const auto& list : {st.reactants, st.products}) {
            for (const auto& id : list) {
                const Molecule* m = grid.molecule(id);
                REQUIRE(m);
                QRectF mr = r.moleculeRect(*m, ov) ;
                INFO(st.arrow.toStdString() << " / " << id.toStdString());
                if (horizontal) CHECK(mr.center().y() / style.bondLength == Catch::Approx(a->y1).epsilon(0.02));
                else CHECK(mr.center().x() / style.bondLength == Catch::Approx(a->x1).epsilon(0.02));
            }
        }
        // Products ahead of the arrow, reactants behind it.
        for (const auto& id : st.products)
            CHECK(geom::dot(grid.molecule(id)->center() - a->head(), dir) > 0);
        for (const auto& id : st.reactants)
            CHECK(geom::dot(grid.molecule(id)->center() - a->tail(), dir) < 0);
    }

    // Nothing lands on anything else.
    for (size_t i = 0; i < grid.molecules.size(); ++i)
        for (size_t j = i + 1; j < grid.molecules.size(); ++j) {
            QRectF a = r.moleculeRect(grid.molecules[i], ov) | r.numberRect(grid.molecules[i], ov);
            QRectF b = r.moleculeRect(grid.molecules[j], ov) | r.numberRect(grid.molecules[j], ov);
            INFO(grid.molecules[i].id.toStdString() + " / " + grid.molecules[j].id.toStdString());
            CHECK_FALSE(a.intersects(b));
        }
}

TEST_CASE("text distances from arrows and structures are style settings") {
    testApp();
    Style s = styles::resolve("style \"t\" based on default\n  arrows\n    text gap: 10 pt\n  numbers\n    gap: 20 pt\n");
    CHECK(s.arrowTextGap == 10);
    CHECK(s.numberGap == 20);
    // Built-ins keep the spacing they always had.
    CHECK(styles::resolveNamed("default").arrowTextGap == Catch::Approx(3.6));
    CHECK(styles::resolveNamed("acs").arrowTextGap == Catch::Approx(3.2));
    CHECK(styles::resolveNamed("slides").numberGap == Catch::Approx(11));

    Document d;
    QString id = edits::addArrow(d, {0, 0}, 4);
    d.arrow(id)->above = "H2O";
    d.arrow(id)->below = "rt";
    d.molecules.push_back(fromSmiles("CCO"));
    d.molecules.back().number = "1";
    ChemOverlay ov;
    Renderer near(styles::resolveNamed("default")), far(s);
    // Text sits further from the arrow, the name further from the structure.
    CHECK(far.arrowGeom(*d.arrow(id), &d).above[0].origin.y() < near.arrowGeom(*d.arrow(id), &d).above[0].origin.y() - 5);
    CHECK(far.arrowGeom(*d.arrow(id), &d).below[0].origin.y() > near.arrowGeom(*d.arrow(id), &d).below[0].origin.y() + 5);
    CHECK(far.numberRect(d.molecules[0], ov).top() > near.numberRect(d.molecules[0], ov).top() + 10);
}

TEST_CASE("rings on atoms: through a chain end, one bond away from a chain middle") {
    // Propane's middle carbon: benzene hangs off a new bond (isopropylbenzene), not through the atom.
    Document d;
    QString a = edits::addAtom(d, {0, 0});
    QString mid = edits::bondToPoint(d, a, {0.866, -0.5});
    edits::bondToPoint(d, mid, {1.732, 0});
    edits::attachRing(d, mid, 6, true);
    CHECK(chem::info(d.molecules[0]).smiles == "CC(C)c1ccccc1");
    // No atom of the new ring sits on top of an old one.
    for (const auto& p : d.molecules[0].atoms)
        for (const auto& q : d.molecules[0].atoms)
            if (p.id != q.id) CHECK(geom::len(p.pos() - q.pos()) > 0.5);
    // A chain end becomes a ring atom: ethane's end gives toluene.
    Document e;
    QString x = edits::addAtom(e, {0, 0});
    QString y = edits::bondToPoint(e, x, {1, 0});
    edits::attachRing(e, y, 6, true);
    CHECK(chem::info(e.molecules[0]).smiles == "Cc1ccccc1");
    // A saturated ring on a two-bond carbon is spiro.
    Document s;
    QString s0 = edits::addAtom(s, {0, 0});
    QString s1 = edits::bondToPoint(s, s0, {0.866, -0.5});
    edits::bondToPoint(s, s1, {1.732, 0});
    edits::attachRing(s, s1, 6, false);
    CHECK(s.molecules[0].atoms.size() == 8);
}
TEST_CASE("groups: acetyl on chain ends and middles, custom groups, carried in files") {
    // Ac on ethane's end turns that carbon into the acetyl: acetone's skeleton CC(C)=O.
    Document d;
    QString a = edits::addAtom(d, {0, 0});
    QString b = edits::bondToPoint(d, a, {1, 0});
    edits::attachGroup(d, b, "Ac");
    CHECK(chem::info(d.molecules[0]).smiles == "CC(C)=O");
    // On propane's middle carbon it hangs off a new bond: 3-methylbutan-2-one.
    Document e;
    QString e0 = edits::addAtom(e, {0, 0});
    QString e1 = edits::bondToPoint(e, e0, {0.866, -0.5});
    edits::bondToPoint(e, e1, {1.732, 0});
    QString lab = edits::attachGroup(e, e1, "Ac");
    CHECK(lab != e1);
    CHECK(e.molecules[0].atom(lab)->label == "Ac");
    CHECK(chem::info(e.molecules[0]).smiles == "CC(=O)C(C)C");

    // A custom group (trityl) works in formulas and expands like a built-in.
    CHECK(labels::checkGroup("Tr", "C(c1ccccc1)c1ccccc1").contains("*"));
    CHECK(labels::checkGroup("C", "*C").contains("element"));
    CHECK(labels::checkGroup("Tr", "*C(c1ccccc1)(c1ccccc1)c1ccccc1").isEmpty());
    labels::setCustomGroups({{"Tr", "*C(c1ccccc1)(c1ccccc1)c1ccccc1"}});
    Document t;
    QString o2 = edits::addAtom(t, {5, 0}, "O");
    QString tr = edits::bondToPoint(t, o2, {6, 0});
    edits::attachGroup(t, tr, "Tr");
    const Molecule* trMol = t.moleculeOfAtom(tr);
    CHECK(chem::info(*trMol).formula == "C19H16O");  // triphenylmethanol
    CHECK(labels::tokens("OTr") == QStringList{"O", "Tr"});
    // Saved files carry the definition; on a computer without it, opening the file brings it back.
    QByteArray json = io::toJson(t, false);
    CHECK(json.contains("\"groups\""));
    labels::setCustomGroups({});
    CHECK(labels::fragmentSmiles("Tr").isEmpty());
    auto back = io::fromJson(json);
    REQUIRE(back);
    CHECK(labels::fragmentSmiles("Tr") == "*C(c1ccccc1)(c1ccccc1)c1ccccc1");
    CHECK(chem::info(*back->moleculeOfAtom(tr)).formula == "C19H16O");
}
TEST_CASE("files: .cmfx is the extension, .chemfox and .chemdoc still open") {
    auto d = io::loadFile(QStringLiteral(CHEMFOX_SOURCE_DIR) + "/samples/fischer.cmfx");
    REQUIRE(d);
    QDir tmp(QDir::tempPath());
    for (const char* ext : {".cmfx", ".chemfox", ".chemdoc"}) {
        QString p = tmp.filePath(QString("chemfox_ext_test") + ext);
        REQUIRE(io::saveFile(p, *d));
        auto back = io::loadFile(p);
        REQUIRE(back);
        CHECK(back->molecules.size() == d->molecules.size());
        QFile::remove(p);
    }
}
TEST_CASE("updates: version comparison and picking the newest release") {
    using cd::updates::compareVersions;
    CHECK(compareVersions("0.2.1", "0.2.0") > 0);
    CHECK(compareVersions("v0.10.0", "0.9.9") > 0);
    CHECK(compareVersions("0.2.0", "v0.2.0") == 0);
    CHECK(compareVersions("1.0.0-beta.2", "1.0.0") < 0);
    CHECK(compareVersions("1.0.0-beta.10", "1.0.0-beta.2") > 0);
    CHECK(compareVersions("1.0.0-alpha", "1.0.0-beta") < 0);
    QJsonArray list;
    auto rel = [](const char* tag, bool draft) {
        return QJsonObject{{"tag_name", tag}, {"draft", draft}, {"html_url", QString("https://x/") + tag}, {"body", "notes"}};
    };
    list << rel("v0.2.0", false) << rel("v0.3.0", true) << rel("v0.2.1", false) << rel("nightly", false);
    auto r = cd::updates::newestRelease(list);
    CHECK(r.tag == "v0.2.1");  // the draft and the non-version tag are ignored
    CHECK(r.url == "https://x/v0.2.1");
}
TEST_CASE("atoms: isotopes, map numbers and explicit hydrogens") {
    testApp();
    Document d;
    auto ids = edits::insertMolecules(d, {fromSmiles("CCO")}, {0, 0});
    REQUIRE(ids.size() == 1);
    const QString c = d.molecules[0].atoms[0].id;
    const QString formula = chem::info(d.molecules[0]).formula;

    // An explicit H changes the drawing, not the formula; removing it gives the same structure back.
    QString h = edits::addExplicitH(d, c);
    REQUIRE_FALSE(h.isEmpty());
    CHECK(d.molecules[0].atoms.size() == 4);
    CHECK(d.molecules[0].atom(h)->el == "H");
    CHECK(chem::info(d.molecules[0]).formula == formula);
    CHECK(edits::removeExplicitH(d, c) == 1);
    CHECK(d.molecules[0].atoms.size() == 3);

    // Isotope and map number: in SMILES, on the drawn label, and through save and reopen.
    edits::setIsotope(d, c, 13);
    edits::setMapNumber(d, c, 5);
    CHECK(chem::smiles(d.molecules[0]).contains("13C"));
    Style st;
    Renderer r(st);
    CHECK(r.atomLabel(d.molecules[0], *d.molecules[0].atom(c), ChemOverlay{}).visible);  // 13C shows even as a chain carbon
    auto back = io::fromJson(io::toJson(d, false));
    REQUIRE(back);
    CHECK(back->molecules[0].atom(c)->isotope == 13);
    CHECK(back->molecules[0].atom(c)->map == 5);
    edits::setCharge(d, c, -1);
    CHECK(d.molecules[0].atom(c)->charge == -1);
}

TEST_CASE("hydrogens set by hand leave the charge alone") {
    testApp();
    Document d;
    auto ids = edits::insertMolecules(d, {fromSmiles("CCO")}, {0, 0});
    REQUIRE(ids.size() == 1);
    Molecule& m = d.molecules[0];
    const QString ch3 = m.atoms[0].id;
    REQUIRE(chem::analyze(m).implicitH.value(ch3) == 3);
    CHECK(chem::info(m).formula == "C2H6O");

    // One hydrogen fewer: the drawing and the formula follow, the charge does not.
    edits::changeHCount(d, ch3, -1, 3);
    CHECK(d.molecules[0].atom(ch3)->hCount == 2);
    CHECK(d.molecules[0].atom(ch3)->charge == 0);
    CHECK(chem::analyze(d.molecules[0]).implicitH.value(ch3) == 2);
    CHECK(chem::info(d.molecules[0]).formula == "C2H5O");
    const double lighter = chem::info(d.molecules[0]).mw;

    // And one more, from what is drawn now.
    edits::changeHCount(d, ch3, 1, 2);
    CHECK(d.molecules[0].atom(ch3)->hCount == 3);
    CHECK(chem::info(d.molecules[0]).mw > lighter);

    // None at all, then back to automatic.
    edits::setHCount(d, ch3, 0);
    CHECK(chem::analyze(d.molecules[0]).implicitH.value(ch3) == 0);
    CHECK(d.molecules[0].atom(ch3)->charge == 0);
    edits::setHCount(d, ch3, -1);
    CHECK(d.molecules[0].atom(ch3)->hCount == -1);
    CHECK(chem::analyze(d.molecules[0]).implicitH.value(ch3) == 3);

    // Too many hydrogens for the element is flagged like any other odd valence.
    edits::setHCount(d, ch3, 6);
    CHECK(chem::analyze(d.molecules[0]).badValence.contains(ch3));

    // Saving keeps the count; a plain document has none to keep.
    auto back = io::fromJson(io::toJson(d, false));
    REQUIRE(back);
    CHECK(back->molecules[0].atom(ch3)->hCount == 6);
}

TEST_CASE("dashed and resonance bonds are drawing, not chemistry") {
    testApp();
    Document d;
    // Acetate drawn as a resonance hybrid: two half bonds to the oxygens.
    auto ids = edits::insertMolecules(d, {fromSmiles("CC(=O)O")}, {0, 0});
    REQUIRE(ids.size() == 1);
    Molecule& m = d.molecules[0];
    const QString formula = chem::info(m).formula;
    for (auto& b : m.bonds)
        if (m.atom(b.a)->el == "O" || m.atom(b.b)->el == "O") {
            edits::setBondOrder(d, b.id, 1);
            edits::setBondLine(d, b.id, BondLine::Resonance);
        }
    int halves = 0;
    for (const auto& b : d.molecules[0].bonds) halves += b.line == BondLine::Resonance;
    CHECK(halves == 2);
    // The order still says what the chemistry counts, so the formula follows the drawn single bonds.
    CHECK(chem::info(d.molecules[0]).formula != formula);
    CHECK(chem::info(d.molecules[0]).ok);

    // The extra dashed line is drawn: a resonance bond covers more than a plain single one.
    Style st;
    Renderer r(st);
    ChemOverlay ov;
    Document plain = d;
    for (auto& b : plain.molecules[0].bonds) b.line = BondLine::Plain;
    QImage with = io::renderImage(d, r, ov, 150), without = io::renderImage(plain, r, ov, 150);
    auto ink = [](const QImage& im) {
        int n = 0;
        for (int y = 0; y < im.height(); ++y)
            for (int x = 0; x < im.width(); ++x) n += qGray(im.pixel(x, y)) < 128;
        return n;
    };
    CHECK(ink(with) > ink(without));

    // Saved, reopened, and written as format 3 because it needs it.
    const QByteArray json = io::toJson(d, false);
    CHECK(json.contains("\"line\": \"resonance\""));
    CHECK(json.contains("\"version\": 3"));
    auto back = io::fromJson(json);
    REQUIRE(back);
    int backHalves = 0;
    for (const auto& b : back->molecules[0].bonds) backHalves += b.line == BondLine::Resonance;
    CHECK(backHalves == 2);

    // A dashed (partial) bond travels the same way, and a document using neither stays format 1.
    edits::setBondLine(d, d.molecules[0].bonds[0].id, BondLine::Dashed);
    auto back2 = io::fromJson(io::toJson(d, false));
    REQUIRE(back2);
    CHECK(back2->molecules[0].bonds[0].line == BondLine::Dashed);
    CHECK(io::toJson(plain, false).contains("\"version\": 1"));
}

TEST_CASE("a half bond's dashed line runs level with its solid one") {
    testApp();
    // One horizontal bond between two bare carbons, drawn as a half bond.
    Document d;
    const QString a = edits::addAtom(d, {2, 3});
    edits::growBond(d, a, 1, QPointF(5, 3));
    REQUIRE(d.molecules.size() == 1);
    REQUIRE(d.molecules[0].bonds.size() == 1);
    edits::setBondLine(d, d.molecules[0].bonds[0].id, BondLine::Resonance);

    Style st;
    Renderer r(st);
    const QImage img = io::renderImage(d, r, ChemOverlay{}, 150);

    // The two lines are the only ink, one row-band each: take the first and last rows carrying any.
    struct Span { int lo = INT_MAX, hi = -1; };
    QMap<int, Span> rows;
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x)
            if (qGray(img.pixel(x, y)) < 128) {
                Span& sp = rows[y];
                sp.lo = std::min(sp.lo, x);
                sp.hi = std::max(sp.hi, x);
            }
    REQUIRE(rows.size() >= 2);
    const Span first = rows.first(), last = rows.last();
    REQUIRE(first.hi > first.lo);
    REQUIRE(last.hi > last.lo);

    // Level at both ends, within a dash: the pair reads as one bond, the way a double bond's two
    // lines do, rather than a short dashed line floating beside a long solid one.
    const double dash = std::max(1.6, st.bondLength * 0.16) * 150 / 72.0;
    CHECK(std::abs(first.lo - last.lo) <= dash);
    CHECK(std::abs(first.hi - last.hi) <= dash);

    // One of the two is dashed: its row has gaps along it, the other none.
    auto gapsIn = [&](int y, int lo, int hi) {
        int gaps = 0;
        bool wasInk = false;
        for (int x = lo; x <= hi; ++x) {
            const bool isInk = qGray(img.pixel(x, y)) < 128;
            gaps += wasInk && !isInk;
            wasInk = isInk;
        }
        return gaps;
    };
    const int topGaps = gapsIn(rows.firstKey(), first.lo, first.hi);
    const int bottomGaps = gapsIn(rows.lastKey(), last.lo, last.hi);
    CHECK(std::max(topGaps, bottomGaps) >= 1);
    CHECK(std::min(topGaps, bottomGaps) == 0);
}

TEST_CASE("resonance brackets: charge outside, moved, copied and saved") {
    testApp();
    Document d;
    edits::placeRing(d, {0, 0}, 6, true);
    const QString id = edits::addBracket(d, QRectF(-2, -2, 4, 4));
    REQUIRE(d.bracket(id));
    d.bracket(id)->label = "2-";
    d.bracket(id)->sub = "n";

    Style st;
    Renderer r(st);
    const BracketGeom g = r.bracketGeom(*d.bracket(id));
    CHECK(g.box.width() == Approx(4 * st.bondLength));
    CHECK_FALSE(g.labelRect.isNull());
    CHECK(g.labelRect.left() > g.box.right());        // the charge sits outside the right bracket
    CHECK(g.subRect.top() > g.labelRect.top());       // the subscript below it
    CHECK(r.documentBounds(d, ChemOverlay{}).contains(g.bounds));

    // Moving, flipping and duplicating treat them like any other object.
    edits::moveObjects(d, {id}, {1, 0});
    CHECK(d.bracket(id)->rect().left() == Approx(-1));
    edits::transformObjects(d, {id}, -1, 0, 0, 1);
    CHECK(d.bracket(id)->rect().width() == Approx(4));  // upright, mirrored about its own centre
    QSet<QString> copies = edits::duplicate(d, {id}, {1, 1});
    REQUIRE(copies.size() == 1);
    CHECK(d.brackets.size() == 2);
    CHECK(d.bracket(*copies.begin())->label == "2-");

    // Round trip, including the shape and colour, and only in a document that has them.
    d.bracket(id)->kind = "curly";
    d.bracket(id)->color = "#1f9d55";
    const QByteArray json = io::toJson(d, false);
    CHECK(json.contains("\"type\": \"brackets\""));
    auto back = io::fromJson(json);
    REQUIRE(back);
    REQUIRE(back->brackets.size() == 2);
    CHECK(back->bracket(id)->kind == "curly");
    CHECK(back->bracket(id)->color == "#1f9d55");
    CHECK(back->bracket(id)->sub == "n");

    // Copy and paste take the brackets that were selected, and only those.
    CHECK(io::subset(d, {id}).brackets.size() == 1);
    // Deleting is by id, like everything else.
    edits::remove(d, id);
    CHECK(d.brackets.size() == 1);
    CHECK_FALSE(d.empty());
}

TEST_CASE("group as label, duplicate and stacking order") {
    testApp();
    Document d;
    edits::insertMolecules(d, {fromSmiles("CC(=O)OCC")}, {0, 0});  // ethyl acetate, atoms in SMILES order
    const Molecule& m = d.molecules[0];
    const QString formula = chem::info(m).formula;
    QStringList a;
    for (const auto& at : m.atoms) a << at.id;

    // Atoms joined to the rest by two bonds can't become one label.
    QString err;
    Document refused = d;
    CHECK(edits::groupAsLabel(refused, {a[1], a[2]}, "X", &err).isEmpty());
    CHECK_FALSE(err.isEmpty());

    // The ethoxy part becomes an OEt label on its oxygen; the formula is unchanged.
    QString anchor = edits::groupAsLabel(d, {a[3], a[4], a[5]}, "OEt", &err);
    CHECK(anchor == a[3]);
    REQUIRE(d.molecules.size() == 1);
    CHECK(d.molecules[0].atoms.size() == 4);
    CHECK(d.molecules[0].atom(anchor)->label == "OEt");
    CHECK(chem::info(d.molecules[0]).formula == formula);

    // Duplicates get fresh ids, sit at the offset, and don't copy the compound number.
    d.molecules[0].number = "1";
    const QString orig = d.molecules[0].id;
    const QPointF c0 = d.molecules[0].center();
    QSet<QString> copies = edits::duplicate(d, {orig}, QPointF(1, 1));
    REQUIRE(copies.size() == 1);
    REQUIRE(d.molecules.size() == 2);
    const Molecule& dup = d.molecules[1];
    CHECK(dup.id != orig);
    CHECK(dup.number.isEmpty());
    CHECK(dup.atoms[0].id != d.molecules[0].atoms[0].id);
    CHECK(dup.center().x() == Approx(c0.x() + 1));

    // Stacking: front moves to the end of the list (drawn last), back to the start; others keep their order.
    Document t;
    QString t1 = edits::addText(t, {0, 0}, "one"), t2 = edits::addText(t, {1, 0}, "two"), t3 = edits::addText(t, {2, 0}, "three");
    edits::restack(t, {t1}, true);
    CHECK(QStringList{t.texts[0].id, t.texts[1].id, t.texts[2].id} == QStringList{t2, t3, t1});
    edits::restack(t, {t3}, false);
    CHECK(QStringList{t.texts[0].id, t.texts[1].id, t.texts[2].id} == QStringList{t3, t2, t1});
}

TEST_CASE("text: whole-line bold and italic; alignment and aromatic display round-trip") {
    testApp();
    CHECK(textlines::restyle("Hello\nWorld", true, false) == "**Hello**\n**World**");
    const QString both = textlines::restyle("**Hello**\n**World**", true, true);
    CHECK(both == "***Hello***\n***World***");
    CHECK(textlines::allBold(both));
    CHECK(textlines::allItalic(both));
    CHECK_FALSE(textlines::allItalic("**Hello**"));
    CHECK(textlines::restyle(both, false, false) == "Hello\nWorld");
    auto runs = labels::markupRuns("***Hello***");
    REQUIRE_FALSE(runs.empty());
    CHECK(runs[0].bold);
    CHECK(runs[0].italic);

    Document d;
    edits::insertMolecules(d, {fromSmiles("c1ccccc1")}, {0, 0});
    CHECK(styles::resolve("style \"x\" based on slides\n  aromatic circles: yes\n").aromaticCircles);
    CHECK_FALSE(chem::analyze(d.molecules[0]).aromaticRings.empty());
    d.molecules[0].aromatic = "circles";
    QString tid = edits::addText(d, {0, 3}, "a\nlonger line");
    d.text(tid)->align = "center";
    auto back = io::fromJson(io::toJson(d, false));
    REQUIRE(back);
    CHECK(back->molecules[0].aromatic == "circles");
    CHECK(back->texts[0].align == "center");
}

TEST_CASE("labels: charges keep clear of bonds; group labels colour only their element") {
    testApp();
    Style st = styles::resolveNamed("dark");  // atom colours on
    Renderer r(st);
    // An alkoxide whose one bond leaves to the top right: the charge must not sit on it.
    Molecule m = fromSmiles("C[O-]");
    Atom* o = nullptr;
    for (auto& a : m.atoms) if (a.el == "O") o = &a;
    REQUIRE(o);
    for (auto& a : m.atoms) if (&a != o) a.setPos(o->pos() + QPointF(std::cos(-M_PI / 4), std::sin(-M_PI / 4)));
    AtomLabel L = r.atomLabel(m, *o, ChemOverlay{});
    REQUIRE(L.blocks.size() == 2);  // the O, then the charge
    const QPointF c = r.toPt(o->pos());
    QPointF charge = L.blocks.back().origin - c;
    QPointF bond = r.toPt(m.atoms[0].pos()) - c;
    if (&m.atoms[0] == o) bond = r.toPt(m.atoms[1].pos()) - c;
    CHECK(geom::dot(geom::unit(charge), geom::unit(bond)) < 0.5);
    // With no bond in the way it stays top right.
    Molecule lone = fromSmiles("[OH-]");
    AtomLabel L2 = r.atomLabel(lone, lone.atoms[0], ChemOverlay{});
    CHECK(L2.blocks.back().origin.x() > r.toPt(lone.atoms[0].pos()).x());

    // OMe: only the O is red; Me uses the text colour.
    Molecule ome = fromSmiles("CC");
    ome.atoms[1].label = "OMe";
    ome.atoms[1].el = "O";
    AtomLabel L3 = r.atomLabel(ome, ome.atoms[1], ChemOverlay{});
    CHECK(L3.splitColor);
    CHECK(L3.restColor == st.textColor);
    CHECK(L3.color != st.textColor);
    CHECK(L3.anchorRight - L3.anchorLeft < r.runsWidth({{"OMe"}}, r.labelFont()) * 0.6);
}

TEST_CASE("bond geometry: wedges and centred double bonds meet their neighbours cleanly") {
    testApp();
    Style st = styles::resolveNamed("default");
    Renderer r(st);
    const QPointF up(std::cos(-M_PI / 3), std::sin(-M_PI / 3));  // 120 degrees from the wedge

    SECTION("a wedge's wide end lies along the next bond, not square across its own") {
        Molecule m = fromSmiles("CCC");
        m.atoms[0].setPos({0, 0});
        m.atoms[1].setPos({1, 0});
        m.atoms[2].setPos(QPointF(1, 0) + up);
        for (auto& b : m.bonds)
            if (b.has(m.atoms[0].id)) { b.a = m.atoms[0].id; b.b = m.atoms[1].id; b.stereo = BondStereo::Wedge; }
        Document d;
        edits::insertMolecules(d, {m}, {0, 0});
        const SvgShapes sh = svgShapes(io::svgBytes(d, r, ChemOverlay{}));
        REQUIRE(sh.polygons.size() == 1);
        REQUIRE(sh.lines.size() == 1);
        const auto& line = sh.lines[0];
        const double scale = geom::len(line[1] - line[0]) / st.bondLength;
        // Two vertices make the narrow tip, a bond length away; every other vertex sits on the other bond's stroke,
        // so the wide end lies flush along it.
        const auto& poly = sh.polygons[0];
        CHECK(poly.size() > 4);
        int tip = 0;
        for (const auto& q : poly) {
            const double dist = distToLine(q, line[0], line[1]);
            if (dist > st.bondLength * scale * 0.5) ++tip;
            else CHECK(dist <= (st.lineWidth / 2) * scale + 1e-3);
        }
        CHECK(tip == 2);
    }

    SECTION("a centred C=O is symmetric on a slanted bond and meets both bonds at the carbon") {
        Molecule m = fromSmiles("CC(C)=O");  // atoms: C, C, C, O
        const QPointF c(0, 0);
        m.atoms[1].setPos(c);
        m.atoms[3].setPos(c + QPointF(std::cos(-M_PI / 6), std::sin(-M_PI / 6)));
        m.atoms[0].setPos(c + QPointF(std::cos(7 * M_PI / 6), std::sin(7 * M_PI / 6)));
        m.atoms[2].setPos(c + QPointF(0, 1));
        Document d;
        edits::insertMolecules(d, {m}, {0, 0});
        const SvgShapes sh = svgShapes(io::svgBytes(d, r, ChemOverlay{}));
        REQUIRE(sh.lines.size() == 4);
        // The two methyl bonds are the full bond length; the C=O lines are the two parallel to each other.
        std::vector<std::vector<QPointF>> methyl, carbonyl;
        const QPointF dirO = geom::unit(QPointF(std::cos(-M_PI / 6), std::sin(-M_PI / 6)));
        for (const auto& l : sh.lines)
            (std::abs(geom::cross(geom::unit(l[1] - l[0]), dirO)) < 1e-3 ? carbonyl : methyl).push_back(l);
        REQUIRE(carbonyl.size() == 2);
        REQUIRE(methyl.size() == 2);
        auto alongEnd = [&](const std::vector<QPointF>& l) {
            return std::max(geom::dot(l[0], dirO), geom::dot(l[1], dirO));
        };
        auto alongStart = [&](const std::vector<QPointF>& l) {
            return std::min(geom::dot(l[0], dirO), geom::dot(l[1], dirO));
        };
        CHECK(alongEnd(carbonyl[0]) == Approx(alongEnd(carbonyl[1])).margin(1e-3));
        // At the carbon each line ends on one of the methyl bonds.
        for (const auto& l : carbonyl) {
            const QPointF start = geom::dot(l[0], dirO) < geom::dot(l[1], dirO) ? l[0] : l[1];
            double nearest = 1e9;
            for (const auto& mb : methyl) nearest = std::min(nearest, distToLine(start, mb[0], mb[1]));
            CHECK(nearest < 1e-3);
        }
        // The methyls sit symmetrically about the C=O, so the two lines start level too.
        CHECK(alongStart(carbonyl[0]) == Approx(alongStart(carbonyl[1])).margin(1e-3));
    }
}

TEST_CASE("bonding two atoms merges their structures whichever way the bond is drawn") {
    // The target structure may sit before or after the starting one in the document.
    // Both orders must land one merged structure with the new bond in it.
    for (bool targetFirst : {false, true}) {
        Document d;
        QString early = edits::addAtom(d, {2, 2});
        QString late = edits::addAtom(d, {6, 2});
        const QString from = targetFirst ? late : early;
        const QString to = targetFirst ? early : late;
        QString bond = edits::bondAtoms(d, from, to, 1);
        CHECK_FALSE(bond.isEmpty());
        REQUIRE(d.molecules.size() == 1);
        const Molecule& m = d.molecules[0];
        CHECK(m.atoms.size() == 2);
        REQUIRE(m.bonds.size() == 1);
        CHECK(m.bondBetween(from, to) != nullptr);
        CHECK(d.moleculeOfBond(bond) != nullptr);
    }
}

TEST_CASE("bonding across structures leaves the others alone") {
    // With a third structure in the document, the bond must go into the merged structure,
    // and the bystander must survive untouched.
    Document d;
    QString a = edits::addAtom(d, {2, 2});
    QString b = edits::addAtom(d, {6, 2});
    QString c = edits::addAtom(d, {10, 2});
    const QString bystander = d.moleculeOfAtom(c)->id;
    QString bond = edits::bondAtoms(d, b, a, 1);
    CHECK_FALSE(bond.isEmpty());
    REQUIRE(d.molecules.size() == 2);
    CHECK(d.molecule(bystander) != nullptr);
    const Molecule* m = d.moleculeOfBond(bond);
    REQUIRE(m != nullptr);
    CHECK(m->id != bystander);
    CHECK(m->atoms.size() == 2);
    CHECK(d.moleculeOfAtom(c)->atoms.size() == 1);
}
