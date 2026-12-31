#pragma once
// The drop-down of asset names APE's own asset fields show while typing.

namespace ba
{
// Gives a QLineEdit that list for an asset type ("xmodel"). A picked name counts as a finished edit. APE main thread.
bool AttachAssetList(void* lineEdit, const char* type);
}
