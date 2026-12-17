// Uniform partial opacity attenuates light rather than blocking it. Keep textured holes on the cutout path.
bool PeCastsTint(Mesh_Constants mesh)
{
    const bool blend = mesh.renderType == 3u && mesh.baseColorAlpha > 0.0f && mesh.baseColorAlpha < 1.0f;
    const bool cutout = mesh.alphaCut > 0.0f || (mesh.editorFlags & 1024u) != 0u;
    return mesh.renderType == 4u || (blend && !cutout);
}
