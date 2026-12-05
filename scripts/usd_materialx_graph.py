"""Read a composed UsdShade graph without loading MaterialX into the viewer."""

import functools
import hashlib
import json
import math

from pxr import Sdf, Usd, UsdShade


def value_data(value):
    if isinstance(value, Sdf.AssetPath):
        # Houdini resolves opdef: to the URI itself; standalone OpenUSD leaves
        # it unresolved. Its identity must be independent of the host resolver.
        return {
            "asset": value.path,
            "resolved": (
                "" if value.path.startswith("opdef:") else value.resolvedPath
            ),
        }
    if value is None or isinstance(value, (str, bool, int)):
        return value
    if isinstance(value, float):
        if not math.isfinite(value):
            raise ValueError("Nonfinite MaterialX input")
        return value
    return [value_data(v) for v in value]


def graph_data(material, time=Usd.TimeCode.Default()):
    """Flatten NodeGraph interfaces, retaining all connection paths for checks."""
    stage = material.GetPrim().GetStage()
    nodes = {}
    visiting = set()

    def resolve(attr, seen=()):
        path = str(attr.GetPath())
        if path in seen:
            raise ValueError(f"Cyclic MaterialX interface: {path}")
        links = attr.GetConnections()
        if len(links) > 1:
            raise ValueError(f"Multiple MaterialX sources: {path}")
        if links:
            source = stage.GetAttributeAtPath(links[0])
            if not source:
                raise ValueError(
                    f"Missing MaterialX connection: {path} -> {links[0]}"
                )
            if source.GetPrim().IsA(
                UsdShade.Shader
            ) and source.GetName().startswith("outputs:"):
                shader = UsdShade.Shader(source.GetPrim())
                # A string or file name made by a node (a constant, a primvar reader's fallback): its value, as UE's
                # materials take file names and strings as constants. A primvar's per-prim value is not read.
                folded = _string_source(shader, str(attr.GetTypeName()))
                if (
                    folded == ""
                ):  # the node's input is unset: its default, an empty string
                    return dict(
                        attribute=path,
                        type=str(attr.GetTypeName()),
                        value="",
                        colorspace="",
                        trace=[path],
                    )
                if folded is not None:
                    result = resolve(folded, seen + (path,))
                    return dict(result, trace=[path] + result["trace"])
                visit(shader)
                return dict(
                    node=str(shader.GetPath()),
                    output=source.GetBaseName(),
                    trace=[path, str(links[0])],
                )
            result = resolve(source, seen + (path,))
            return dict(result, trace=[path] + result["trace"])
        value = attr.Get(time)
        return dict(
            attribute=path,
            type=str(attr.GetTypeName()),
            value=value_data(value),
            colorspace=str(attr.GetColorSpace()),
            trace=[path],
        )

    def visit(shader):
        path = str(shader.GetPath())
        if path in visiting:
            raise ValueError(f"Cyclic MaterialX shader: {path}")
        if path in nodes:
            return
        visiting.add(path)
        if shader.GetImplementationSource() != UsdShade.Tokens.id:
            raise ValueError(
                f"Inline MaterialX needs an info:id implementation: {path}"
            )
        identity = shader.GetIdAttr().Get()
        if not identity:
            raise ValueError(
                f"Inline MaterialX needs a nodedef info:id: {path}"
            )
        inputs = {
            str(p.GetBaseName()): resolve(p.GetAttr())
            for p in sorted(
                shader.GetInputs(), key=lambda p: str(p.GetBaseName())
            )
            if not str(p.GetBaseName()).startswith("unreal:")
        }
        nodes[path] = dict(id=str(identity), inputs=inputs)
        visiting.remove(path)

    terminals = {}
    for key, output in (
        ("terminal", material.GetSurfaceOutput("mtlx")),
        ("displacement", material.GetDisplacementOutput("mtlx")),
        ("volume", material.GetVolumeOutput("mtlx")),
    ):
        if output and output.GetAttr().GetConnections():
            terminals[key] = resolve(output.GetAttr())
            if "node" not in terminals[key]:
                raise ValueError(
                    f"MaterialX {key} has no shader: {material.GetPath()}"
                )
    if "terminal" not in terminals and "volume" not in terminals:
        raise ValueError(f"No MaterialX surface: {material.GetPath()}")
    return dict(
        material=str(material.GetPath()),
        **terminals,
        nodes=dict(sorted(nodes.items())),
    )


# Nodes whose string or file name output is one of their inputs: a constant's value, a primvar reader's fallback.
_STRING_SOURCES = {
    "ND_constant_string": "value",
    "ND_constant_filename": "value",
    "ND_UsdPrimvarReader_string": "fallback",
    "ND_UsdPrimvarReader_filename": "fallback",
    "ND_dot_string": "in",
    "ND_dot_filename": "in",
    "ND_geompropvalueuniform_string": "default",
    "ND_geompropvalueuniform_filename": "default",
}


def _string_source(shader, type_name):
    if type_name not in ("string", "asset", "token"):
        return None
    name = _STRING_SOURCES.get(str(shader.GetIdAttr().Get()))
    if name is None:
        return None
    port = shader.GetInput(name)
    return port.GetAttr() if port else ""


def graph_signature(graph, mutable=()):
    data = json.loads(json.dumps(graph))
    for node in data["nodes"].values():
        for item in node["inputs"].values():
            if item.get("attribute") in mutable:
                item["value"] = "<editable>"
    return hashlib.sha256(
        json.dumps(data, sort_keys=True, separators=(",", ":")).encode()
    ).hexdigest()


def rebase_graph(graph, old_root, new_root):
    """Rebase USD property identities after reference composition, not asset filenames."""
    data = json.loads(json.dumps(graph))

    def location(path):
        return (
            new_root + path[len(old_root) :]
            if path == old_root
            or path.startswith(old_root + "/")
            or path.startswith(old_root + ".")
            else path
        )

    def port(item):
        for key in ("node", "attribute"):
            if key in item:
                item[key] = location(item[key])
        item["trace"] = [location(p) for p in item.get("trace", [])]
        return item

    data["material"] = location(data["material"])
    for key in ("terminal", "displacement", "volume"):
        if key in data:
            data[key] = port(data[key])
    data["nodes"] = {
        location(path): dict(
            node, inputs={n: port(v) for n, v in node["inputs"].items()}
        )
        for path, node in data["nodes"].items()
    }
    return data


# What hdUE translates at render time (src/hydra/materials.cpp: readSurface and SurfaceReader::trace): these surfaces,
# and inputs reached through these nodes. Keep the two in step.
RUNTIME_SURFACES = (
    "ND_standard_surface_surfaceshader",
    "ND_open_pbr_surface_surfaceshader",
    "ND_UsdPreviewSurface_surfaceshader",
    "UsdPreviewSurface",
)
RUNTIME_NODES = (
    "ND_image_",
    "ND_tiledimage_",
    "UsdUVTexture",
    "ND_geompropvalue_vector2",
    "ND_geompropvalue_color3",
    "ND_geompropvalue_vector3",
    "UsdPrimvarReader_",
    "ND_texcoord_",
    "UsdTransform2d",
    "ND_place2d_",
    "ND_constant_",
    "ND_convert_",
    "ND_dot_",
    "ND_extract_",
    "ND_normalmap",
)


# The surface inputs materials.cpp's readMaterialX reads (its standardSurface and openPbr tables); any other authored
# input has no effect at render time. Keep in step with materials.cpp.
RUNTIME_SURFACE_INPUTS = {
    "ND_standard_surface_surfaceshader": (
        "base",
        "base_color",
        "metalness",
        "specular",
        "specular_color",
        "specular_roughness",
        "specular_IOR",
        "coat",
        "coat_color",
        "coat_roughness",
        "sheen",
        "sheen_color",
        "sheen_roughness",
        "subsurface",
        "subsurface_color",
        "subsurface_radius",
        "subsurface_scale",
        "transmission",
        "transmission_color",
        "transmission_depth",
        "emission",
        "emission_color",
        "opacity",
        "thin_walled",
        "normal",
    ),
    "ND_open_pbr_surface_surfaceshader": (
        "base_weight",
        "base_color",
        "base_metalness",
        "specular_weight",
        "specular_color",
        "specular_roughness",
        "specular_ior",
        "coat_weight",
        "coat_color",
        "coat_roughness",
        "fuzz_weight",
        "fuzz_color",
        "fuzz_roughness",
        "subsurface_weight",
        "subsurface_color",
        "subsurface_radius",
        "subsurface_radius_scale",
        "transmission_weight",
        "transmission_color",
        "transmission_depth",
        "emission_luminance",
        "emission_color",
        "geometry_opacity",
        "geometry_thin_walled",
        "geometry_normal",
    ),
}


# The surface inputs materials.cpp reads as colours (SurfaceReader::color: readPreviewSurface, readMaterialX): their
# images are converted from their colour space, and an untagged 8-bit one drives a colour slot, which decodes as sRGB
# (bridge.h hdue_texture_is_color). Keep in step with materials.cpp.
COLOR_SURFACE_INPUTS = {
    "ND_standard_surface_surfaceshader": (
        "base_color",
        "specular_color",
        "coat_color",
        "sheen_color",
        "subsurface_color",
        "emission_color",
        "transmission_color",
    ),
    "ND_open_pbr_surface_surfaceshader": (
        "base_color",
        "specular_color",
        "coat_color",
        "fuzz_color",
        "subsurface_color",
        "emission_color",
        "transmission_color",
    ),
    "ND_UsdPreviewSurface_surfaceshader": (
        "diffuseColor",
        "emissiveColor",
        "specularColor",
    ),
}


def reaches_color(graph, path, shading, input_type):
    """Whether node path drives a colour input of a shading node downstream, through any nodes: one of
    COLOR_SURFACE_INPUTS, or on a shading node the render-time translation does not read (Lama's, ...) a colour-typed
    input. shading(path): whether a node is a shading node (a BSDF, a surface: where the walk stops); input_type(path,
    name): an input's USD type name.
    """
    consumers = {}
    for consumer, node in graph["nodes"].items():
        for name, item in node["inputs"].items():
            if "node" in item:
                consumers.setdefault(item["node"], []).append((consumer, name))
    pending, seen = [path], {path}
    while pending:
        for consumer, name in consumers.get(pending.pop(), ()):
            if shading(consumer):
                identity = graph["nodes"][consumer]["id"]
                table = next(
                    (
                        names
                        for prefix, names in COLOR_SURFACE_INPUTS.items()
                        if identity.startswith(prefix)
                    ),
                    None,
                )
                if (
                    name in table
                    if table is not None
                    else input_type(consumer, name).startswith("color")
                ):
                    return True
            elif consumer not in seen:
                seen.add(consumer)
                pending.append(consumer)
    return False


def _uv_transform(nodes, image):
    """What materials.cpp's uvTransform reads for an image: its tiling, or the transform node on its coordinates
    (None: the coordinates as they are).
    """
    if image["id"].startswith("ND_tiledimage_"):
        place = image
    else:
        link = image["inputs"].get(
            "st" if image["id"] == "UsdUVTexture" else "texcoord", {}
        )
        place = nodes.get(link.get("node"))
        if not place or not place["id"].startswith(
            ("UsdTransform2d", "ND_place2d_")
        ):
            return None
    values = {
        name: item.get("value")
        for name, item in place["inputs"].items()
        if name not in ("in", "texcoord", "file")
    }
    return place["id"] + json.dumps(values, sort_keys=True)


@functools.cache
def _nodedef_defaults(identity):
    """A nodedef's input defaults from MaterialX's standard libraries, loaded as export_usd_materialx.definitions
    loads them, and only when an unread input is authored; empty without MaterialX's Python (every authored input then
    counts).
    """
    try:
        import MaterialX as mx
    except ImportError:
        return {}
    library = mx.createDocument()
    mx.loadLibraries(
        mx.getDefaultDataLibraryFolders(),
        mx.getDefaultDataSearchPath(),
        library,
    )
    nodedef = library.getNodeDef(identity)
    if nodedef is None:
        return {}
    values = {}
    for port in nodedef.getActiveInputs():
        value = port.getValue()
        if value is not None:
            values[port.getName()] = (
                list(value.asTuple()) if hasattr(value, "asTuple") else value
            )
    return values


def _same(value, default):
    """Whether an authored value (USD's float precision) equals a nodedef default."""
    if isinstance(value, list) and isinstance(default, list):
        return len(value) == len(default) and all(
            _same(a, b) for a, b in zip(value, default, strict=True)
        )
    if isinstance(value, bool) or isinstance(default, bool):
        return value == default
    if isinstance(value, (int, float)) and isinstance(default, (int, float)):
        return math.isclose(value, default, rel_tol=1e-6, abs_tol=1e-9)
    return value == default


def needs_import(graph):
    """Whether hdUE's render-time translation cannot express graph (a node it would leave at its constant, or a
    surface it does not read), so UE's MaterialX importer must prepare it.
    """
    nodes = graph["nodes"]
    # Volumes have no render-time translation; a displacement does when it is MaterialX's displacement node.
    if "volume" in graph or "terminal" not in graph:
        return True
    surface = nodes[graph["terminal"]["node"]]
    if not surface["id"].startswith(RUNTIME_SURFACES):
        return True
    for prefix, read in RUNTIME_SURFACE_INPUTS.items():
        if surface["id"].startswith(prefix) and any(
            name not in read
            and (
                "node" in item
                or item.get("value") is not None
                # An input authored at its nodedef's default (Houdini writes coat_IOR 1.5) changes nothing.
                and not _same(
                    item["value"], _nodedef_defaults(surface["id"]).get(name)
                )
            )
            for name, item in surface["inputs"].items()
        ):
            return True
    # One UV transform per material at render time, from the first textured input.
    images = [
        n
        for n in nodes.values()
        if n["id"].startswith(("ND_image_", "ND_tiledimage_", "UsdUVTexture"))
    ]
    if len({_uv_transform(nodes, n) for n in images}) > 1:
        return True
    terminals = {graph["terminal"]["node"]}
    if "displacement" in graph:
        terminals.add(graph["displacement"]["node"])
        if not nodes[graph["displacement"]["node"]]["id"].startswith(
            "ND_displacement_"
        ):
            return True
    for path, node in nodes.items():
        if path in terminals:
            continue
        identity = node["id"]
        arithmetic = ("ND_multiply_", "ND_add_", "ND_subtract_", "ND_remap_")
        if identity.startswith(arithmetic) and "vector2" in identity:
            # Arithmetic on texture coordinates: render time transforms them through place2d only.
            return True
        if identity.startswith(arithmetic[:3]):
            # A constant factor or offset scales or shifts the other input; two nodes combine as hdUE does not.
            if all("node" in node["inputs"].get(i, {}) for i in ("in1", "in2")):
                return True
        elif identity.startswith("ND_mix_") and not identity.endswith(
            ("shader", "df")
        ):
            # bg + (fg - bg) * mix scales and offsets the one input a node drives; with two it blends two nodes.
            driven = (
                "node" in node["inputs"].get(i, {}) for i in ("fg", "bg", "mix")
            )
            if sum(driven) != 1:
                return True
        elif identity.startswith(
            ("ND_remap_", "ND_place2d_", "UsdTransform2d")
        ):
            # The render-time translation reads a remap's ranges and a transform's inputs as constants.
            if any(
                "node" in item
                for name, item in node["inputs"].items()
                if name not in ("texcoord", "in")
            ):
                return True
        elif not identity.startswith(RUNTIME_NODES):
            return True
    return False


def _masked(graph, root):
    """The graph rebased to root, with every numeric value masked: the values an imported material may expose as
    parameters (bind_usd_materialx_library.py binds float, colour and vector inputs).
    """
    data = rebase_graph(graph, graph["material"], root)
    for node in data["nodes"].values():
        for item in node["inputs"].values():
            value = item.get("value")
            if isinstance(value, float) or (
                isinstance(value, list)
                and value
                and all(isinstance(v, (int, float)) for v in value)
            ):
                item["value"] = "<number>"
    return data


def structure_key(graph):
    """A prepared MaterialX graph's lookup key: its nodes, connections, files and non-numeric values, independent of
    the material's path. Values the import kept as parameters can then change without a new preparation; an entry's
    usd_graph_signature checks the ones it baked in.
    """
    # With IMPORT_VERSION: a published entry stores its structure, so one prepared by another version stops matching.
    return f"{IMPORT_VERSION}:{graph_signature(_masked(graph, '/M'))}"


# What UE's import makes of a graph besides the graph itself: hdUE's corrections after Interchange
# (HdUEImportMaterialXCommandlet.cpp), materialx_lowering.py's rewrites and export_usd_materialx.py's output. Bump it
# when any of them changes what UE imports: published live materials of another version stop matching and age out
# (live_materials.clean).
# 5: image colour spaces as the render-time translation decodes them (image_color_space). 6: colour values converted
# from the OCIO scene_linear role (export_usd_materialx.record). 7: an image's decoding chosen by the surface input it
# reaches (reaches_color), colour images converted from their OCIO colour space and untagged float images linear.
# 8: the Path Tracer's refraction reads specular_IOR (HdUECorrectRefractionIOR). 9: Realtime's too. 10: a colour EXR
# keeps its three channels (TC_HDR). 11: a surface tint stays under the Path Tracer's limit (HdUECorrectSurfaceTint).
IMPORT_VERSION = 11


def request_key(graph):
    """The exact identity of a graph to prepare, values included, independent of the material's path."""
    signature = graph_signature(rebase_graph(graph, graph["material"], "/M"))
    return hashlib.sha256(f"{IMPORT_VERSION}:{signature}".encode()).hexdigest()


def image_color_space(space, kind, where="", floating=False):
    """The colour space an image file is exported with for UE's MaterialX importer, as hdUE's render-time translation
    decodes it: names it reads as sRGB-encoded (color_management.cpp HdUESRGBColorSpace: "srgb" without "lin") become
    srgb_texture, the one name UE's importer decodes as sRGB (MaterialXSurfaceShaderAbstract.h:475-477); an untagged or
    auto 8-bit colour image is sRGB, as the render-time translation decodes 8-bit colour slots (Scene.cpp TextureSRGB);
    untagged data and untagged float images (floating: EXR, HDR) stay linear (the document's lin_rec709). kind is
    "color" (the image reaches a colour input: reaches_color), "data" or "normal"; a normal map is raw, and
    sRGB-encoded normals are refused (where names the input). Colour images in another space are converted before
    (export_usd_materialx.record). Keep in step with color_management.cpp.
    """
    lower = (space or "").lower()
    srgb = "srgb" in lower and "lin" not in lower
    if kind == "normal":
        if srgb:
            raise ValueError(
                f"normalmap image must use raw/linear data: {where or space}"
            )
        return "raw"
    if srgb or (kind == "color" and lower in ("", "auto") and not floating):
        return "srgb_texture"
    return "" if lower == "auto" else space or ""
