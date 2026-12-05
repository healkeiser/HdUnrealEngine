#pragma once
#include "Materials/Material.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionStaticBool.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"

// The Substrate-StandardSurface-Translucent call Material's Refraction pin reads, or null.
inline UMaterialExpressionMaterialFunctionCall* HdUETranslucentCall(UMaterial* Material) {
    auto* Call = Cast<UMaterialExpressionMaterialFunctionCall>(Material->GetEditorOnlyData()->Refraction.Expression);
    return Call && Call->MaterialFunction &&
                   Call->MaterialFunction->GetPathName().EndsWith(TEXT("/Substrate-StandardSurface-Translucent."
                                                                       "Substrate-StandardSurface-Translucent"))
               ? Call
               : nullptr;
}

// At transmission_depth 0, transmission_color tints the surface: the function stores it as a mean free path across a
// 0.01 cm layer, which the Path Tracer reads as that layer only while every channel's is under 1 cm
// (Apply-ResidencyPatch.ps1), a transmittance under exp(-0.01). One brighter channel made the object an absorbing
// medium (a pale green glass, (0.942, 1, 0.9884), came out deep green). Scales such a colour under the limit in the
// graph, keeping its hue, whatever drives it (a live parameter, an image); white absorbs nothing either way. Call it
// before HdUECorrectRefractionIOR, which takes the Refraction pin off the call. Returns whether it changed the
// material. shortcut: up to 1% darker per crossing than authored; exact once the patch reads the depth itself.
inline bool HdUECorrectSurfaceTint(UMaterial* Material) {
    auto* Call = HdUETranslucentCall(Material);
    if (!Call) return false;
    FExpressionInput* Color = nullptr;
    const FExpressionInput* Depth = nullptr;
    for (FFunctionExpressionInput& Input : Call->FunctionInputs) {
        if (!Input.ExpressionInput || !Input.Input.Expression) continue;
        if (Input.ExpressionInput->InputName == TEXT("transmission_color")) Color = &Input.Input;
        if (Input.ExpressionInput->InputName == TEXT("transmission_depth")) Depth = &Input.Input;
    }
    if (!Color) return false;  // the function's own colour: white
    auto* Tint = NewObject<UMaterialExpressionCustom>(Material);
    Tint->Description = TEXT("Surface tint under the Path Tracer's limit");
    Tint->OutputType = CMOT_Float3;
    Tint->Inputs.SetNum(Depth ? 2 : 1);
    Tint->Inputs[0].InputName = TEXT("Color");
    Tint->Inputs[0].Input.Connect(Color->OutputIndex, Color->Expression);
    if (Depth) {
        Tint->Inputs[1].InputName = TEXT("Depth");
        Tint->Inputs[1].Input.Connect(Depth->OutputIndex, Depth->Expression);
    }
    Tint->Code = FString::Printf(TEXT("float Top = max(Color.r, max(Color.g, Color.b));\n"
                                      "return %sTop <= 0.99 || min(Color.r, min(Color.g, Color.b)) >= 1 ? Color : "
                                      "Color * (0.99 / Top);"),
                                 Depth ? TEXT("Depth > 0 || ") : TEXT(""));
    Material->GetExpressionCollection().AddExpression(Tint);
    Color->Connect(0, Tint);
    return true;
}

// UE 5.8.4's Substrate-StandardSurface-Translucent switches its "Refraction (IOR)" output on Path Tracing Quality: 1
// outside the Path Tracer and, in it, a reroute named SpecularIOR that reads the function's `specular` input (the
// specular weight), not `specular_IOR` (its OpenPBR function reads specular_ior there): glass of specular weight 1
// passed light straight through in every render mode, whatever its IOR. Gives the Refraction pin what feeds the call's
// specular_IOR instead (MaterialX's default, 1.5, when nothing does), in Realtime too, as UE's own glass setup does
// (its ray tracing guide: "Use the Refraction input to control the index of refraction"), and 1 for a thin_walled
// surface: a shell without thickness bends nothing (the Path Tracer refracts it like a solid otherwise, and UE's
// screen-space refraction would distort what is behind a pane). For a material whose Refraction pin reads that output;
// call it before PostEditChange. Returns whether it changed the material.
inline bool HdUECorrectRefractionIOR(UMaterial* Material) {
    FScalarMaterialInput& Refraction = Material->GetEditorOnlyData()->Refraction;
    const auto* Call = HdUETranslucentCall(Material);
    if (!Call) return false;
    const FExpressionInput* IOR = nullptr;
    bool Thin = false;
    for (const FFunctionExpressionInput& Input : Call->FunctionInputs) {
        if (!Input.ExpressionInput || !Input.Input.Expression) continue;
        if (Input.ExpressionInput->InputName == TEXT("specular_IOR")) IOR = &Input.Input;
        if (Input.ExpressionInput->InputName != TEXT("thin_walled")) continue;
        if (const auto* Bool = Cast<UMaterialExpressionStaticBool>(Input.Input.Expression)) Thin = Bool->Value;
        if (const auto* Parameter = Cast<UMaterialExpressionStaticBoolParameter>(Input.Input.Expression))
            Thin = Parameter->DefaultValue;
    }
    if (IOR && !Thin) {
        Refraction.Connect(IOR->OutputIndex, IOR->Expression);
    } else {
        auto* Constant = NewObject<UMaterialExpressionConstant>(Material);
        Constant->R = Thin ? 1.f : 1.5f;
        Material->GetExpressionCollection().AddExpression(Constant);
        Refraction.Connect(0, Constant);
    }
    return true;
}
