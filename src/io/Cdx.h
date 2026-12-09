#pragma once
// The drawing layer of a ChemDraw file (arrows, captions, labels, reaction steps), which RDKit's
// parser skips. CDX is ChemDraw's object model; binary .cdx and XML .cdxml are two encodings of it,
// read here into the same tree so everything after that is shared. Coordinates are ChemDraw points,
// y down.

#include <QByteArray>
#include <QHash>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <optional>
#include <vector>

namespace cd::io::cdx {

struct Text {
    quint32 id = 0;
    QString text;            // lines separated by '\n'
    QRectF box;              // may be empty when the file gave no bounding box
    QPointF pos;             // ChemDraw's anchor: start (or centre) of the first baseline
    QString align;           // "", "center" or "right"
    bool bold = false;       // every run bold
    double size = 0;         // font size in points (the largest run), 0 if not given
    QRectF rect() const { return box.isValid() ? box : QRectF(pos, QSizeF(0.01, 0.01)); }
};

struct Arrow {
    std::vector<quint32> ids;  // the arrow and any older <graphic> standing in for it
    QPointF tail, head;
    std::optional<QPointF> arcCenter;  // set for an arc (angularSize != 0)
    double angularSize = 0;            // degrees
    QString headPos = "Full", tailPos = "None";  // None, Full, HalfLeft, HalfRight
    QString headType;                  // Solid, Hollow, Angle
    double shaftSpacing = 0;           // > 0: a double shaft (equilibrium or retrosynthetic)
    QString noGo;                      // Cross, Hash
    bool dashed = false;
    bool retro = false, equilibrium = false, resonance = false;  // from older <graphic> arrows
};

struct Step {
    std::vector<quint32> reactants, products, arrows, above, below;
};

struct Drawing {
    double bondLength = 0;                       // the document's bond length, if given
    double captionSize = 0;                      // the document's caption font size, points, if given
    QHash<quint32, QPointF> nodes;               // every atom node's position, by id
    std::vector<Text> texts;                     // captions: text not belonging to an atom
    QHash<quint32, Text> labelFragments;         // one-node fragments that are really text ("STR")
    QHash<quint32, std::vector<quint32>> parts;  // group or fragment id -> top-level fragment ids in it
    QHash<quint32, QRectF> fragmentBoxes;
    std::vector<Arrow> arrows;
    std::vector<QPointF> plusSigns;              // ChemDraw "+" symbols
    std::vector<std::vector<Step>> schemes;
    int arrowIndex(quint32 id) const;            // -1 if no arrow has this id
};

// Fails only on data that is neither CDX nor well-formed XML.
std::optional<Drawing> parseDrawing(const QByteArray& data, QString* error = nullptr);

}  // namespace cd::io::cdx
