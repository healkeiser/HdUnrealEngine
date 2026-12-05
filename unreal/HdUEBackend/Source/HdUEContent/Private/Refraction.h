#pragma once
#include "Materials/Material.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionPathTracingQualitySwitch.h"
#include "Materials/MaterialExpressionStaticBool.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"

// UE 5.8.4's Substrate-StandardSurface-Translucent gives its "Refraction (IOR)" output 1 outside the Path Tracer and,
// in the Path Tracer, a reroute named SpecularIOR that reads the function's `specular` input (the specular weight), not
// `specular_IOR` (its OpenPBR function reads specular_ior there): glass of specular weight 1 passed light straight
// through, whatever its IOR. Gives the Path Tracer what feeds the call's specular_IOR instead (MaterialX's default,
// 1.5, when nothing does), and 1 to a thin_walled surface: a shell without thickness bends nothing (the Path Tracer
// refracts it like a solid otherwise). Outside the Path Tracer the function's own output stays. For a material whose
// Refraction pin reads that output; call it before PostEditChange. Returns whether it changed the material.
inline bool HdUECorrectRefractionIOR(UMaterial* Material) {
    FScalarMaterialInput& Refraction = Material->GetEditorOnlyData()->Refraction;
    const auto* Call = Cast<UMaterialExpressionMaterialFunctionCall>(Refraction.Expression);
    if (!Call || !Call->MaterialFunction ||
        !Call->MaterialFunction->GetPathName().EndsWith(TEXT("/Substrate-StandardSurface-Translucent."
                                                             "Substrate-StandardSurface-Translucent")))
        return false;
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
    auto* Switch = NewObject<UMaterialExpressionPathTracingQualitySwitch>(Material);
    Switch->Normal.Connect(Refraction.OutputIndex, Refraction.Expression);
    if (IOR && !Thin) {
        Switch->PathTraced.Connect(IOR->OutputIndex, IOR->Expression);
    } else {
        auto* Constant = NewObject<UMaterialExpressionConstant>(Material);
        Constant->R = Thin ? 1.f : 1.5f;
        Material->GetExpressionCollection().AddExpression(Constant);
        Switch->PathTraced.Connect(0, Constant);
    }
    Material->GetExpressionCollection().AddExpression(Switch);
    Refraction.Connect(0, Switch);
    return true;
}
