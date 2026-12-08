#include "io/Cdx.h"

#include <QSet>
#include <QStringList>
#include <QXmlStreamReader>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <functional>

namespace cd::io::cdx {

namespace {

// One object of either format, with CDXML's element and attribute names. Binary CDX properties are
// translated into the attribute strings CDXML would have, so a single interpreter reads both.
struct Elem {
    QString tag;
    QHash<QString, QString> attr;
    QString text;          // a <t>'s text
    int runs = 0, boldRuns = 0;
    double size = 0;       // the largest run's font size, points
    std::vector<Elem> kids;
    QString get(const QString& k) const { return attr.value(k); }
    quint32 id() const { return attr.value("id").toUInt(); }
};

// --- binary CDX ----------------------------------------------------------------------------------
// Tags and enum values from Revvity's CDXConstants.h (BSD 3-Clause, github.com/Glysade/chemdraw).

const char* objectName(quint16 tag) {
    switch (tag) {
    case 0x8000: return "CDXML";
    case 0x8001: return "page";
    case 0x8002: return "group";
    case 0x8003: return "fragment";
    case 0x8004: return "n";
    case 0x8005: return "b";
    case 0x8006: return "t";
    case 0x8007: return "graphic";
    case 0x800d: return "scheme";
    case 0x800e: return "step";
    case 0x8021: return "arrow";
    default: return "other";
    }
}

QString pick(const QStringList& names, qint64 v, qint64 first = 0) {
    const qint64 i = v - first;
    return i >= 0 && i < names.size() ? names[int(i)] : QString::number(v);
}

class CdxReader {
public:
    explicit CdxReader(const QByteArray& d) : d_(d) {}

    bool read(Elem& root) {
        // "VjCD0100", 04 03 02 01, ten reserved bytes, then the document object.
        if (!d_.startsWith("VjCD0100") || d_.size() < 28) return false;
        pos_ = 22;
        quint16 tag = 0;
        if (!u16(tag) || tag != 0x8000) return false;
        quint32 id = 0;
        if (!u32(id)) return false;
        root.tag = objectName(tag);
        readObject(root, 0);
        return true;  // a truncated file keeps what was read
    }

private:
    const QByteArray& d_;
    qsizetype pos_ = 0;

    bool have(qsizetype n) const { return pos_ + n <= d_.size(); }
    bool u16(quint16& v) {
        if (!have(2)) return false;
        v = qFromLittleEndian<quint16>(d_.constData() + pos_);
        pos_ += 2;
        return true;
    }
    bool u32(quint32& v) {
        if (!have(4)) return false;
        v = qFromLittleEndian<quint32>(d_.constData() + pos_);
        pos_ += 4;
        return true;
    }

    void readObject(Elem& e, int depth) {
        while (true) {
            quint16 tag = 0;
            if (!u16(tag) || tag == 0) return;
            if (tag & 0x8000) {
                quint32 id = 0;
                if (!u32(id)) return;
                Elem kid;
                kid.tag = objectName(tag);
                kid.attr["id"] = QString::number(id);
                if (depth < 64) readObject(kid, depth + 1);
                else return;
                e.kids.push_back(std::move(kid));
                continue;
            }
            quint16 len16 = 0;
            if (!u16(len16)) return;
            quint32 len = len16;
            if (len16 == 0xFFFF && !u32(len)) return;
            if (!have(len)) { pos_ = d_.size(); return; }
            property(e, tag, QByteArray::fromRawData(d_.constData() + pos_, len));
            pos_ += len;
        }
    }

    static qint64 integer(const QByteArray& v) {
        switch (v.size()) {
        case 1: return qint8(v[0]);
        case 2: return qFromLittleEndian<qint16>(v.constData());
        case 4: return qFromLittleEndian<qint32>(v.constData());
        default: return 0;
        }
    }
    static double coord(const QByteArray& v, int i) {
        return qFromLittleEndian<qint32>(v.constData() + 4 * i) / 65536.0;
    }
    static QString num(double x) { return QString::number(x, 'f', 4); }

    // CDXString: style-run count, 10-byte runs (start, font, face, size, colour), then the characters.
    static void string(Elem& e, const QByteArray& v, bool utf8) {
        if (v.size() < 2) return;
        const int n = qFromLittleEndian<quint16>(v.constData());
        const qsizetype start = 2 + qsizetype(n) * 10;
        if (start > v.size()) return;
        int bold = 0;
        double size = 0;
        for (int i = 0; i < n; ++i) {
            const char* run = v.constData() + 2 + i * 10;
            bold += qFromLittleEndian<quint16>(run + 4) & 1;
            size = std::max(size, qFromLittleEndian<quint16>(run + 6) / 20.0);  // twentieths of a point
        }
        const QByteArray chars = v.mid(start);
        e.text = utf8 ? QString::fromUtf8(chars) : QString::fromLatin1(chars);
        e.runs = n;
        e.boldRuns = bold;
        e.size = size;
        if (utf8) e.attr["_utf8"] = "1";
    }

    static void property(Elem& e, quint16 tag, const QByteArray& v) {
        static const QStringList nodeTypes{"Unspecified", "Element", "ElementList", "ElementListNickname", "Nickname",
                                           "Fragment", "Formula", "GenericNickname", "AnonymousAlternativeGroup",
                                           "NamedAlternativeGroup", "MultiAttachment", "VariableAttachment",
                                           "ExternalConnectionPoint", "LinkNode", "Monomer"};
        static const QStringList justification{"Right", "Left", "Center", "Full", "Above", "Below", "Auto", "BestInitial"};
        static const QStringList graphicTypes{"Undefined", "Line", "Arc", "Rectangle", "Oval", "Orbital", "Bracket", "Symbol"};
        static const QStringList symbolTypes{"LonePair", "Electron", "RadicalCation", "RadicalAnion", "CirclePlus",
                                             "CircleMinus", "Dagger", "DoubleDagger", "Plus", "Minus"};
        static const QStringList headTypes{"Unspecified", "Solid", "Hollow", "Angle"};
        static const QStringList headPositions{"Unspecified", "None", "Full", "HalfLeft", "HalfRight"};
        static const QStringList noGo{"Unspecified", "None", "Cross", "Hash"};
        auto ids = [&](const char* name) {
            QStringList out;
            for (qsizetype i = 0; i + 4 <= v.size(); i += 4) out << QString::number(qFromLittleEndian<quint32>(v.constData() + i));
            e.attr[name] = out.join(' ');
        };
        auto point3 = [&](const char* name) {
            if (v.size() >= 12) e.attr[name] = num(coord(v, 0)) + ' ' + num(coord(v, 1)) + ' ' + num(coord(v, 2));
        };
        switch (tag) {
        case 0x0200:  // 2DPosition, stored y then x
            if (v.size() >= 8) e.attr["p"] = num(coord(v, 1)) + ' ' + num(coord(v, 0));
            break;
        case 0x0204:  // BoundingBox, stored top left bottom right
            if (v.size() >= 16)
                e.attr["BoundingBox"] = num(coord(v, 1)) + ' ' + num(coord(v, 0)) + ' ' + num(coord(v, 3)) + ' ' + num(coord(v, 2));
            break;
        case 0x0207: point3("Head3D"); break;
        case 0x0208: point3("Tail3D"); break;
        case 0x020D: point3("Center3D"); break;
        case 0x0400: e.attr["NodeType"] = pick(nodeTypes, integer(v)); break;
        case 0x0700: if (!e.attr.contains("_utf8")) string(e, v, false); break;
        case 0x0709: string(e, v, true); break;
        case 0x0701: e.attr["Justification"] = pick(justification, integer(v), -1); break;
        case 0x080C: e.attr["CaptionJustification"] = pick(justification, integer(v), -1); break;
        case 0x0805: if (v.size() >= 4) e.attr["BondLength"] = num(coord(v, 0)); break;
        case 0x080B:  // CaptionStyle: font, face, size (twentieths of a point), colour
            if (v.size() >= 6) e.attr["CaptionSize"] = QString::number(qFromLittleEndian<quint16>(v.constData() + 4) / 20.0);
            break;
        case 0x081D: e.attr["CaptionSize"] = QString::number(integer(v) / 20.0); break;
        case 0x0A00: e.attr["GraphicType"] = pick(graphicTypes, integer(v)); break;
        case 0x0A01: if (integer(v) & 1) e.attr["LineType"] = "Dashed"; break;
        case 0x0A02: e.attr["ArrowType"] = QString::number(integer(v)); break;
        case 0x0A07: e.attr["SymbolType"] = pick(symbolTypes, integer(v)); break;
        case 0x0A21: e.attr["AngularSize"] = QString::number(integer(v) / 10.0); break;
        case 0x0A2F: e.attr["ArrowheadType"] = pick(headTypes, integer(v)); break;
        case 0x0A33: e.attr["ArrowShaftSpacing"] = QString::number(integer(v)); break;
        case 0x0A35: e.attr["ArrowheadHead"] = pick(headPositions, integer(v)); break;
        case 0x0A36: e.attr["ArrowheadTail"] = pick(headPositions, integer(v)); break;
        case 0x0A3B: e.attr["NoGo"] = pick(noGo, integer(v)); break;
        case 0x0C01: ids("ReactionStepReactants"); break;
        case 0x0C02: ids("ReactionStepProducts"); break;
        case 0x0C04: ids("ReactionStepArrows"); break;
        case 0x0C05: ids("ReactionStepObjectsAboveArrow"); break;
        case 0x0C06: ids("ReactionStepObjectsBelowArrow"); break;
        default: break;
        }
    }
};

// --- CDXML ---------------------------------------------------------------------------------------

// The stack holds the open elements only. Children are appended to the innermost one, so a vector
// that holds an open element never grows while it is open, and the pointers stay valid.
bool readXml(const QByteArray& data, Elem& root, QString* error) {
    QXmlStreamReader x(data);
    std::vector<Elem*> stack;
    Elem* text = nullptr;  // the <t> being read
    while (!x.atEnd()) {
        x.readNext();
        if (x.isStartElement()) {
            Elem e;
            e.tag = x.name().toString();
            for (const auto& a : x.attributes()) e.attr[a.name().toString()] = a.value().toString();
            if (stack.empty()) {
                root = std::move(e);
                stack.push_back(&root);
                continue;
            }
            if (e.tag == "s" && text) {
                const int face = e.attr.value("face").toInt();
                const QString s = x.readElementText(QXmlStreamReader::IncludeChildElements);
                text->text += s;
                if (!s.trimmed().isEmpty()) {
                    ++text->runs;
                    text->boldRuns += face & 1;
                    text->size = std::max(text->size, e.attr.value("size").toDouble());
                }
                continue;  // readElementText consumed the end tag
            }
            Elem* parent = stack.back();
            parent->kids.push_back(std::move(e));
            stack.push_back(&parent->kids.back());
            if (stack.back()->tag == "t") text = stack.back();
        } else if (x.isEndElement()) {
            if (!stack.empty()) {
                if (stack.back() == text) text = nullptr;
                stack.pop_back();
            }
        }
    }
    if (x.hasError()) {
        if (error) *error = x.errorString();
        return false;
    }
    return !root.tag.isEmpty();
}

// --- interpretation ------------------------------------------------------------------------------

std::vector<double> numbers(const QString& s) {
    std::vector<double> out;
    for (const auto& part : s.split(' ', Qt::SkipEmptyParts)) out.push_back(part.toDouble());
    return out;
}

std::vector<quint32> idList(const QString& s) {
    std::vector<quint32> out;
    for (const auto& part : s.split(' ', Qt::SkipEmptyParts)) out.push_back(part.toUInt());
    return out;
}

std::optional<QPointF> point(const QString& s) {
    auto v = numbers(s);
    if (v.size() < 2) return std::nullopt;
    return QPointF(v[0], v[1]);
}

QRectF box(const QString& s) {
    auto v = numbers(s);
    if (v.size() < 4) return {};
    return QRectF(QPointF(v[0], v[1]), QPointF(v[2], v[3])).normalized();
}

// The CDXML ArrowType of an older <graphic> arrow, as CDXArrowType flags.
int arrowFlags(const QString& s) {
    bool isNumber = false;
    const int n = s.toInt(&isNumber);
    if (isNumber) return n;
    static const QHash<QString, int> names{{"NoHead", 0},     {"HalfHead", 1},   {"FullHead", 2},
                                           {"Resonance", 4},  {"Equilibrium", 8}, {"Hollow", 16},
                                           {"RetroSynthetic", 32}, {"NoGo", 64}, {"Dipole", 128}};
    return names.value(s, 2);
}

Text makeText(const Elem& e) {
    Text t;
    t.id = e.id();
    t.text = e.text;
    t.text.replace("\r\n", "\n").replace('\r', '\n');
    while (t.text.endsWith('\n')) t.text.chop(1);
    t.box = box(e.get("BoundingBox"));
    t.pos = point(e.get("p")).value_or(t.box.topLeft());
    const QString j = e.attr.contains("CaptionJustification") ? e.get("CaptionJustification") : e.get("Justification");
    t.align = j == "Center" ? "center" : j == "Right" ? "right" : "";
    t.bold = e.runs > 0 && e.boldRuns == e.runs;
    t.size = e.size;
    return t;
}

const QSet<QString>& labelNodeTypes() {
    static const QSet<QString> s{"Nickname", "Fragment", "GenericNickname", "Formula", "ElementListNickname",
                                 "AnonymousAlternativeGroup", "NamedAlternativeGroup"};
    return s;
}

class Interpreter {
public:
    Drawing d;

    void run(const Elem& root) {
        d.bondLength = root.get("BondLength").toDouble();
        d.captionSize = root.get("CaptionSize").toDouble();
        walk(root, false);
        for (const auto& g : lines_) addGraphicArrow(g);
    }

private:
    struct Line {
        quint32 id;
        QPointF head, tail;
        int flags;
        bool dashed;
    };
    std::vector<Line> lines_;

    // Returns the top-level fragment ids at or below `e`.
    std::vector<quint32> walk(const Elem& e, bool insideNode) {
        std::vector<quint32> frags;
        if (e.tag == "n") {
            if (!insideNode)
                if (auto p = point(e.get("p"))) d.nodes[e.id()] = *p;
            for (const auto& k : e.kids) walk(k, true);
            return {};
        }
        if (e.tag == "t") {
            if (!insideNode && !e.text.trimmed().isEmpty()) d.texts.push_back(makeText(e));
            return {};
        }
        if (e.tag == "arrow") { arrow(e); return {}; }
        if (e.tag == "graphic") { graphic(e); return {}; }
        if (e.tag == "scheme") { scheme(e); return {}; }
        for (const auto& k : e.kids) {
            auto sub = walk(k, insideNode);
            frags.insert(frags.end(), sub.begin(), sub.end());
        }
        if (e.tag == "fragment" && !insideNode) {
            fragment(e);
            return {e.id()};
        }
        if (e.tag == "group") d.parts[e.id()] = frags;
        return frags;
    }

    void fragment(const Elem& e) {
        const quint32 id = e.id();
        d.parts[id] = {id};
        d.fragmentBoxes[id] = box(e.get("BoundingBox"));
        int nodes = 0, bonds = 0;
        const Elem* node = nullptr;
        for (const auto& k : e.kids) {
            if (k.tag == "n") { ++nodes; node = &k; }
            if (k.tag == "b") ++bonds;
        }
        if (nodes != 1 || bonds != 0 || !labelNodeTypes().contains(node->get("NodeType"))) return;
        for (const auto& k : node->kids)
            if (k.tag == "t" && !k.text.trimmed().isEmpty()) {
                Text t = makeText(k);
                t.id = id;
                if (!t.box.isValid()) t.box = d.fragmentBoxes[id];
                d.labelFragments[id] = t;
                return;
            }
    }

    void arrow(const Elem& e) {
        auto head = point(e.get("Head3D")), tail = point(e.get("Tail3D"));
        if (!head || !tail) return;
        Arrow a;
        a.ids = {e.id()};
        a.head = *head;
        a.tail = *tail;
        a.angularSize = e.get("AngularSize").toDouble();
        if (std::abs(a.angularSize) > 0.5) a.arcCenter = point(e.get("Center3D"));
        const QString h = e.get("ArrowheadHead"), t = e.get("ArrowheadTail");
        if (!h.isEmpty() && h != "Unspecified") a.headPos = h;
        if (!t.isEmpty() && t != "Unspecified") a.tailPos = t;
        a.headType = e.get("ArrowheadType");
        a.shaftSpacing = e.get("ArrowShaftSpacing").toDouble();
        a.noGo = e.get("NoGo") == "None" || e.get("NoGo") == "Unspecified" ? QString() : e.get("NoGo");
        a.dashed = e.get("LineType").contains("Dashed");
        d.arrows.push_back(a);
    }

    void graphic(const Elem& e) {
        const QString type = e.get("GraphicType");
        const auto v = numbers(e.get("BoundingBox"));
        if (type == "Symbol" && e.get("SymbolType") == "Plus") {
            if (v.size() >= 4) d.plusSigns.push_back({(v[0] + v[2]) / 2, (v[1] + v[3]) / 2});
        } else if (type == "Line" && v.size() >= 4) {
            // An older-style arrow: the bounding box holds the head point, then the tail point.
            lines_.push_back({e.id(), {v[0], v[1]}, {v[2], v[3]}, arrowFlags(e.get("ArrowType")),
                              e.get("LineType").contains("Dashed")});
        }
    }

    void addGraphicArrow(const Line& g) {
        auto near = [](QPointF a, QPointF b) { return std::hypot(a.x() - b.x(), a.y() - b.y()) < 0.5; };
        for (auto& a : d.arrows)
            if (near(a.head, g.head) && near(a.tail, g.tail)) {
                a.ids.push_back(g.id);  // the same arrow, written twice for older readers
                return;
            }
        if (g.flags == 0 && !g.dashed) return;  // a plain line, not an arrow
        Arrow a;
        a.ids = {g.id};
        a.head = g.head;
        a.tail = g.tail;
        a.headPos = g.flags == 0 ? "None" : (g.flags & 1) ? "HalfLeft" : "Full";
        a.resonance = g.flags & 4;
        a.equilibrium = g.flags & 8;
        if (g.flags & 16) a.headType = "Hollow";
        a.retro = g.flags & 32;
        if (g.flags & 64) a.noGo = "Cross";
        a.dashed = g.dashed;
        d.arrows.push_back(a);
    }

    void scheme(const Elem& e) {
        std::vector<Step> steps;
        for (const auto& k : e.kids) {
            if (k.tag != "step") continue;
            Step s;
            s.reactants = idList(k.get("ReactionStepReactants"));
            s.products = idList(k.get("ReactionStepProducts"));
            s.arrows = idList(k.get("ReactionStepArrows"));
            s.above = idList(k.get("ReactionStepObjectsAboveArrow"));
            s.below = idList(k.get("ReactionStepObjectsBelowArrow"));
            if (!s.reactants.empty() || !s.products.empty() || !s.arrows.empty()) steps.push_back(s);
        }
        if (!steps.empty()) d.schemes.push_back(steps);
    }
};

}  // namespace

int Drawing::arrowIndex(quint32 id) const {
    for (size_t i = 0; i < arrows.size(); ++i)
        for (quint32 a : arrows[i].ids)
            if (a == id) return int(i);
    return -1;
}

std::optional<Drawing> parseDrawing(const QByteArray& data, QString* error) {
    Elem root;
    if (data.startsWith("VjCD")) {
        if (!CdxReader(data).read(root)) {
            if (error) *error = "Not a ChemDraw CDX file";
            return std::nullopt;
        }
    } else if (!readXml(data, root, error)) {
        return std::nullopt;
    }
    Interpreter in;
    in.run(root);
    return in.d;
}

}  // namespace cd::io::cdx
