#pragma once
// ChemDraw import: binary .cdx and XML .cdxml, parsed by RDKit.

#include "core/model/Document.h"

#include <optional>

namespace cd::io {

bool isChemDrawPath(const QString& path);

// The structures where the drawing had them (scaled to bond units, with their wedges and hashes),
// and each reaction step the file records as a scheme step, with a straight arrow drawn between its
// reactants and products. ChemDraw's own arrows, text, captions and styling are not read.
std::optional<Document> loadChemDraw(const QString& path, QString* error = nullptr);
std::optional<Document> chemDrawDocument(const QByteArray& data, QString* error = nullptr);

}  // namespace cd::io
