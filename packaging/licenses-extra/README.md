# Licences for code compiled into RDKit

conda-forge's `librdkit` package ships only RDKit's own licence, but its libraries also contain these
projects. `collect-licenses.ps1` copies the files here into the app's `licenses/rdkit-bundled/` folder.

| File | Project | Where it was taken from |
|---|---|---|
| `InChI-1.07-LICENSE.txt` | InChI 1.07.3 (in `RDKitInchi`) | github.com/IUPAC-InChI/InChI, tag v1.07.3 |
| `coordgenlibs-LICENSE.txt` | coordgenlibs (in `RDKitcoordgen`) | github.com/schrodinger/coordgenlibs |
| `maeparser-LICENSE.txt` | maeparser (in `RDKitmaeparser`) | github.com/schrodinger/maeparser |
| `RingDecomposerLib-LICENSE.txt` | RingDecomposerLib (in `RDKitRingDecomposerLib`) | github.com/rareylab/RingDecomposerLib |
| `Revvity-ChemDraw-LICENSE.txt` | Revvity's ChemDraw file-format code (in `RDKitRDChemDrawLib`) | github.com/Glysade/chemdraw, tag v1.0.14, `chemdraw/license.txt` |
| `expatpp-MPL-1.0-LICENSE.txt` | expatpp, MPL 1.0 (in `RDKitRDChemDrawLib`) | github.com/Glysade/chemdraw, tag v1.0.14, `expatpp/.../expatpp.html`; MPL text from SPDX |

Check these when RDKit is upgraded: the InChI version is printed inside `RDKitInchi.dll`
("Software 1.07.3"), and the ChemDraw tag is `RELEASE_NO` in RDKit's `External/ChemDraw/CMakeLists.txt`.
expat itself is a separate conda-forge package (`libexpat`), so its licence is collected with the others.
