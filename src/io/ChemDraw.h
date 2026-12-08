#pragma once
// ChemDraw import: binary .cdx and XML .cdxml, parsed by RDKit.

#include "core/model/Document.h"

#include <optional>

namespace cd::io {

bool isChemDrawPath(const QString& path);

// The structures where the drawing had them (scaled to bond units, with their wedges and hashes),
// ChemDraw's arrows (straight ones as reaction arrows, arcs as curved arrows with free ends), its
// captions as text boxes, and each reaction step the file records as a scheme step, with the labels
// above and below its arrow ("STR", conditions) as the arrow's text. Text ChemDraw tried and failed
// to read as chemistry comes in as text. Colours, fonts, boxes, brackets and other shapes are not read.
std::optional<Document> loadChemDraw(const QString& path, QString* error = nullptr);
std::optional<Document> chemDrawDocument(const QByteArray& data, QString* error = nullptr);

}  // namespace cd::io
