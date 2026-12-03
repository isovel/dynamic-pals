#define NOMINMAX 
#include <Windows.h>

#include "UI/Views/UIManager.hpp"
#include "ConfigManager.hpp"
#include "NotificationManager.hpp"
#include "SaveManager.hpp"
#include "PalProcessor.hpp"
#include "InputManager.hpp"
#include "Utils.hpp"
#include "DataTypes.hpp"
#include "SettingsStore.hpp"
#include <PalUI/Client.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <cmath>
#include <numbers>
#include <map>
#include <format>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <deque>
#include <optional>
#include <utility>

using namespace RC;
using namespace RC::Unreal;

namespace DynPals {

    struct UIManager::State {
        std::optional<PalUI::Client::Window> Window;
        PalUI::Client::Page Settings;
        PalUI::Client::Page Prefs;
        // One choice row per pack, and the config each of its choices swaps to.
        std::vector<PalUI::Client::Row> PackRows;
        std::vector<std::vector<int>> PackConfigs;
        PalUI::Client::Row CaptureRow;
        // The native key rows, by capture target; invalid on a PalUI without them.
        PalUI::Client::Row MenuBindRow;
        PalUI::Client::Row RerollBindRow;
        std::optional<PalUI::Client::Dialog> Choice;
        std::deque<std::pair<std::wstring, std::function<void(bool)>>> Choices;
        bool bCloseRequested = false;
        // The lock state the title icon shows, so a refresh updates it only on a change.
        bool bShownLocked = false;
        // Unlit each time the menu opens, so a drag on open screen turns the camera at once.
        bool bRotationLocked = false;
        // The game's HUD was hidden for the Inspector, so closing shows it again.
        bool bHUDHidden = false;
    };

    static constexpr std::string_view kHideInvalidIcon = "/Game/Pal/Texture/UI/Main_Menu/T_icon_option_visibility_hide.T_icon_option_visibility_hide";
    static constexpr std::string_view kFocusIcon = "/Game/Pal/Texture/UI/InGame/T_prt_reticle_pal_icon.T_prt_reticle_pal_icon";
    static constexpr std::string_view kRelativeIcon = "/Game/Pal/Texture/UI/InGame/T_icon_compass_00.T_icon_compass_00";
    static constexpr std::string_view kLockIcon = "/Game/Pal/Texture/UI/Main_Menu/T_Icon_lock.T_Icon_lock";
    static constexpr std::string_view kUnlockedIcon = "/Game/Pal/Texture/UI/Main_Menu/T_icon_PalLock_Unlock.T_icon_PalLock_Unlock";
    static constexpr std::string_view kHUDIcon = "/Game/Pal/Texture/UI/Main_Menu/T_icon_Layered_Hide.T_icon_Layered_Hide";
    // Each icon's square, so its drawn part stands about 20 units tall: the textures fill 86%, 47% and 61% of theirs.
    static constexpr double kFocusIconSize = 23.0;
    static constexpr double kRelativeIconSize = 42.0;
    static constexpr double kLockIconSize = 33.0;

    static constexpr double kMenuWidth = 650.0;
    static constexpr double kMenuHeight = 760.0;
    static constexpr PalUI::ScreenPlacement kMenuPlacement{0.05, 0.5, 0.0, 0.5};
    struct WorldBounds { FVector_UE5 Origin; FVector_UE5 BoxExtent; };

    // The pal's mesh asset bounds in its reference pose, placed and scaled by the mesh component;
    // the live actor bounds when the asset can't be read.
    static WorldBounds RestPoseBounds(UObject* Pal) {
        UObject* Mesh = nullptr;
        Utils::GetPropertyValue<UObject*>(Pal, STR("Mesh"), Mesh, true);
        struct { UObject* ReturnValue; } Asset{nullptr};
        if (Mesh) Utils::CallFunction(Mesh, STR("GetSkinnedAsset"), &Asset, true);
        if (Asset.ReturnValue && Utils::IsObjectValid(Asset.ReturnValue)) {
            struct { FVector_UE5 Origin; FVector_UE5 BoxExtent; double SphereRadius; } Local{};
            Utils::CallFunction(Asset.ReturnValue, STR("GetImportedBounds"), &Local, true);
            FVector_UE5 Place{0.0, 0.0, 0.0}, Scale{1.0, 1.0, 1.0};
            Utils::CallFunction(Mesh, STR("K2_GetComponentLocation"), &Place, true);
            Utils::CallFunction(Mesh, STR("K2_GetComponentScale"), &Scale, true);
            const double Size = std::max({std::abs(Scale.X), std::abs(Scale.Y), std::abs(Scale.Z)});
            const double Extent = std::max({Local.BoxExtent.X, Local.BoxExtent.Y, Local.BoxExtent.Z});
            // Only the height of the centre is used, and the mesh's yaw leaves it alone.
            if (Extent > 0.0 && Size > 0.0)
                return {{Place.X, Place.Y, Place.Z + Local.Origin.Z * Scale.Z},
                        {Local.BoxExtent.X * Size, Local.BoxExtent.Y * Size, Local.BoxExtent.Z * Size}};
        }
        struct { bool bOnlyCollidingComponents; uint8_t Pad[7]; FVector_UE5 Origin; FVector_UE5 BoxExtent; } Live{true, {0}, {0.0, 0.0, 0.0}, {0.0, 0.0, 0.0}};
        Utils::CallFunction(Pal, STR("GetActorBounds"), &Live, true);
        return {Live.Origin, Live.BoxExtent};
    }

    // The corner column beside the frame (PalUI's CornerWidth).
    static constexpr double kCornerWidth = 72.0;

    // The share of the screen's width the Inspector and its corner column cover from the left; 0 when unknown.
    static double InspectorRightEdge(UObject* Controller) {
        UObject* Layout = PalCore::FindObject<UObject>(STR("/Script/UMG.Default__WidgetLayoutLibrary"));
        if (!Layout || !Controller) return 0.0;
        struct { UObject* WorldContextObject; double X; double Y; } Size{Controller, 0.0, 0.0};
        Utils::CallFunction(Layout, STR("GetViewportSize"), &Size, true);
        struct { UObject* WorldContextObject; float ReturnValue; } Scale{Controller, 0.0f};
        Utils::CallFunction(Layout, STR("GetViewportScale"), &Scale, true);
        if (Size.X <= 0.0 || Scale.ReturnValue <= 0.0f) return 0.0;
        const double SlateWidth = Size.X / Scale.ReturnValue;
        return kMenuPlacement.AnchorX + (kMenuWidth + kCornerWidth) / SlateWidth;
    }

    // Fades only the HUD layout: the game's SetVisibilityHUD also hides the overlay layer
    // holding PalUI windows, which drops their input lock.
    static void SetGameHUDVisible(UObject* Controller, bool bVisible) {
        if (!Controller) return;
        struct { UObject* ReturnValue; } HUD{nullptr};
        Utils::CallFunction(Controller, STR("GetHUD"), &HUD, true);
        UObject* Layout = nullptr;
        if (!HUD.ReturnValue || !Utils::GetPropertyValue(HUD.ReturnValue, STR("HUDLayout"), Layout, true) || !Layout) return;
        struct { float InOpacity; } Opacity{bVisible ? 1.0f : 0.0f};
        Utils::CallFunction(Layout, STR("SetRenderOpacity"), &Opacity, true);
    }

    UIManager::UIManager() : S(std::make_unique<State>()) {}
    UIManager::~UIManager() = default;

    // Helper: Strips any 8-character hexadecimal fallback hash like " (41BCA68A)" from labels
    static std::wstring StripFallbackHash(std::wstring str) {
        size_t openPos = 0;
        while ((openPos = str.find(L" (", openPos)) != std::wstring::npos) {
            if (openPos + 10 < str.length() && str[openPos + 10] == L')') {
                bool isHex = true;
                for (size_t k = openPos + 2; k < openPos + 10; ++k) {
                    if (!std::iswxdigit(str[k])) {
                        isHex = false;
                        break;
                    }
                }
                if (isHex) {
                    str.erase(openPos, 11);
                    continue;
                }
            }
            openPos += 2;
        }
        return str;
    }

    // --- CONSOLIDATED SCROLL OFFSET CACHER ---

    // --- DEBOUNCED DISK SAVE METHODS ---
    void UIManager::TriggerSaveDebounced() {
        bPendingDiskSave = true;
        LastSliderChangeTime = std::chrono::steady_clock::now();
    }

    void UIManager::FlushPendingSave() {
        if (bPendingDiskSave) {
            bPendingDiskSave = false;
            SaveManager::Get().SaveWorldData();
        }
    }

    // Calls Function on Object with a frame whose parameters Fill writes through At(Name).
    template <typename FillFn, typename ReadFn>
    static bool CallNamed(UObject* Object, const wchar_t* Function, FillFn&& Fill, ReadFn&& Read);

    template <typename FillFn>
    static bool CallNamed(UObject* Object, const wchar_t* Function, FillFn&& Fill) {
        return CallNamed(Object, Function, std::forward<FillFn>(Fill), [](const auto&) {});
    }

    // As above; Read sees the frame after the call, before its values are destroyed.
    template <typename FillFn, typename ReadFn>
    static bool CallNamed(UObject* Object, const wchar_t* Function, FillFn&& Fill, ReadFn&& Read) {
        if (!Object || !Utils::IsObjectValid(Object)) return false;
        UFunction* Func = Object->GetFunctionByNameInChain(Function);
        if (!Func) return false;
        std::vector<std::uint64_t> Frame((Func->GetPropertiesSize() + 7) / 8 + 1, 0);
        auto* Buffer = reinterpret_cast<std::uint8_t*>(Frame.data());
        for (FProperty* Prop = (FProperty*)Func->GetChildProperties(); Prop; Prop = (FProperty*)Utils::GetNextField(Prop)) {
            Prop->InitializeValue_InContainer(Buffer);
        }
        const auto At = [&](const wchar_t* Name) -> std::uint8_t* {
            FProperty* Prop = Func->GetPropertyByNameInChain(Name);
            return Prop ? Prop->ContainerPtrToValuePtr<std::uint8_t>(Buffer) : nullptr;
        };
        Fill(At);
        Utils::SafeProcessEvent(Object, Func, Buffer);
        Read(At);
        for (FProperty* Prop = (FProperty*)Func->GetChildProperties(); Prop; Prop = (FProperty*)Utils::GetNextField(Prop)) {
            Prop->DestroyValue_InContainer(Buffer);
        }
        return true;
    }

    static constexpr const wchar_t* kInframeRenderClass =
        STR("/Game/Pal/Blueprint/UI/SceneCaptureWidget/WBP_PalMonsterInframeRender.WBP_PalMonsterInframeRender_C");
    // ESceneCapturePrimitiveRenderMode::PRM_UseShowOnlyList.
    static constexpr std::uint8_t kShowOnlyList = 2;
    static constexpr std::uint8_t kSceneColour = 0;
    static constexpr float kHiddenViewPercent = 10.0f;
    // The capture's share of the viewport's pixels on each axis comes from the render scale setting; the image
    // scales back to full screen, so above 1 its filtering stands in for the AA the capture skips.
    static constexpr double kMinRenderScale = 0.5, kMaxRenderScale = 3.0;
    // On the player screen, under the game's UI root that holds PalUI's windows.
    static constexpr std::int32_t kCaptureZOrder = -1'000'000;
    // The studio lights' distance from the pal's centre, as a share of the camera's.
    static constexpr double kStudioReach = 0.9;
    static constexpr float kBackdropOpacity = 0.85f;
    static constexpr float kBackdropBlur = 12.0f;
    // A studio light's reach in the viewer when its layout cannot be read.
    static constexpr double kStudioDesignedReach = 150.0;

    static constexpr const wchar_t* kRotateAction = STR("DynPals_Rotate");

    // A bar action row of our own, copied from PaldexToModel so it sorts left of the tab keys; PalUI shows it in the
    // bar while the pal cam is on. The bar draws its icon from the key; the drag guide is drawn over it each frame.
    static bool AddRotateAction() {
        auto* Table = PalCore::FindObject<UDataTable>(STR("/Game/Pal/DataTable/UI/DT_UIInputAction.DT_UIInputAction"));
        if (!Table) return false;
        const FName Rotate(kRotateAction, FNAME_Add);
        if (Table->FindRowUnchecked(Rotate)) return true;
        UScriptStruct* Row = Table->GetRowStruct();
        std::uint8_t* Source = Table->FindRowUnchecked(FName(STR("PaldexToModel"), FNAME_Find));
        if (!Row || !Source) return false;
        Table->AddRow(Rotate, Source, Row);
        std::uint8_t* Data = Table->FindRowUnchecked(Rotate);
        if (!Data) return false;
        if (FProperty* Display = Row->GetPropertyByNameInChain(STR("DisplayName"))) *Display->ContainerPtrToValuePtr<FText>(Data) = FText(STR("Rotate"));
        // A button key, as the bar drops axis keys; a press only lays the window out again.
        if (auto* Keyboard = static_cast<FStructProperty*>(Row->GetPropertyByNameInChain(STR("KeyboardInputTypeInfo")))) {
            auto* Info = const_cast<UStruct*>(static_cast<const UStruct*>(Keyboard->GetStruct()));
            if (FProperty* Key = Info->GetPropertyByNameInChain(STR("Key")))
                *Key->ContainerPtrToValuePtr<FName>(Keyboard->ContainerPtrToValuePtr<std::uint8_t>(Data)) = FName(STR("MiddleMouseButton"), FNAME_Add);
        }
        return true;
    }

    void UIManager::EnablePalCamera() {
        if (!CurrentPlayerController || !TargetPal || bIsPalCameraActive) return;
        StartCapture();
        bIsPalCameraActive = CaptureWidget != nullptr;
    }

    void UIManager::DisablePalCamera() {
        StopCapture();
        bIsPalCameraActive = false;
    }

    void UIManager::UpdatePalCameraRotation(double, bool) {}

    void UIManager::StartCapture() {
        if (CaptureWidget || !TargetPal || !CurrentPlayerController) return;

        auto* Class = PalCore::FindObject<UClass>(kInframeRenderClass);
        if (!Class) Class = static_cast<UClass*>(Utils::LoadAssetSafely(kInframeRenderClass));
        if (!Class) {
            DP_LOG(Warning, "[Capture] {} did not load", kInframeRenderClass);
            return;
        }
        struct { UObject* WorldContextObject; UClass* WidgetType; UObject* OwningPlayer; UObject* ReturnValue; } Made{
            CurrentPlayerController, Class, CurrentPlayerController, nullptr};
        Utils::CallFunction(PalCore::FindObject<UObject>(STR("/Script/UMG.Default__WidgetBlueprintLibrary")),
                            STR("Create"), &Made, true);
        if (!Made.ReturnValue) {
            DP_LOG(Warning, "[Capture] the pal render widget could not be made");
            return;
        }
        CaptureWidget = Made.ReturnValue;

        UObject* Layout = PalCore::FindObject<UObject>(STR("/Script/UMG.Default__WidgetLayoutLibrary"));
        struct { UObject* WorldContextObject; double X; double Y; } Size{CurrentPlayerController, 0.0, 0.0};
        Utils::CallFunction(Layout, STR("GetViewportSize"), &Size, true);
        const double Scale = std::clamp(SaveManager::Get().Settings.CameraRenderScale, kMinRenderScale, kMaxRenderScale);
        struct { std::int32_t X; std::int32_t Y; } Pixels{static_cast<std::int32_t>(Size.X * Scale), static_cast<std::int32_t>(Size.Y * Scale)};
        Utils::CallFunction(CaptureWidget, STR("Initialize_FreeSize"), &Pixels, true);
        struct { std::int32_t ZOrder; bool ReturnValue; } Order{kCaptureZOrder, false};
        Utils::CallFunction(CaptureWidget, STR("AddToPlayerScreen"), &Order, true);
        if (!Order.ReturnValue) DP_LOG(Warning, "[Capture] the player screen refused the pal render widget");

        UObject* Set = nullptr;
        Utils::GetPropertyValue<UObject*>(CaptureWidget, STR("CaptureCamera"), Set, true);
        UObject* Original = nullptr;
        if (Set) Utils::GetPropertyValue<UObject*>(Set, STR("SceneCaptureComponent2D"), Original, true);
        CaptureComponent = Original;
        if (!CaptureComponent) {
            DP_LOG(Warning, "[Capture] the pal render widget has no capture component");
            StopCapture();
            return;
        }
        Utils::CallFunction(CaptureComponent, STR("ClearShowOnlyComponents"), nullptr, true);
        struct { UObject* InActor; bool bIncludeFromChildActors; } Only{TargetPal, true};
        Utils::CallFunction(CaptureComponent, STR("ShowOnlyActorComponents"), &Only, true);
        // As in the game's viewer, only its studio lights reach the pal: both move to lighting channel 2 while captured.
        struct { bool bChannel0; bool bChannel1; bool bChannel2; } StudioOnly{false, false, true};
        for (const wchar_t* Light : {STR("RectLight"), STR("PointLight_1"), STR("PointLight_2")}) {
            UObject* Piece = nullptr;
            Utils::GetPropertyValue<UObject*>(Set, Light, Piece, true);
            if (Piece) Utils::CallFunction(Piece, STR("SetLightingChannels"), &StudioOnly, true);
        }
        {
            auto* Primitive = PalCore::FindObject<UClass>(STR("/Script/Engine.PrimitiveComponent"));
            struct { UClass* ComponentClass; TArray<UObject*> ReturnValue; } Parts{Primitive, {}};
            if (Primitive) Utils::CallFunction(TargetPal, STR("K2_GetComponentsByClass"), &Parts, true);
            for (UObject* Each : Parts.ReturnValue) {
                FProperty* Channels = Each ? Utils::GetProperty(Each, STR("LightingChannels"), true) : nullptr;
                if (!Channels) continue;
                CaptureChannels.emplace_back(Utils::Held(Each), *Channels->ContainerPtrToValuePtr<std::uint8_t>(Each));
                Utils::CallFunction(Each, STR("SetLightingChannels"), &StudioOnly, true);
            }
        }
        Utils::SetPropertyValue<std::uint8_t>(CaptureComponent, STR("PrimitiveRenderMode"), kShowOnlyList, true);
        // Keeps temporal history, which dithered fur and wing materials need.
        Utils::SetPropertyValue<bool>(CaptureComponent, STR("bAlwaysPersistRenderingState"), true, true);
        // SCS_SceneColorHDR keeps the coverage alpha the widget's material cuts the pal out with, over the grid.
        Utils::SetPropertyValue<std::uint8_t>(CaptureComponent, STR("CaptureSource"), kSceneColour, true);

        UObject* CameraManager = nullptr;
        Utils::GetPropertyValue<UObject*>(CurrentPlayerController, STR("PlayerCameraManager"), CameraManager, true);
        float Fov = 90.0f;
        if (CameraManager) Utils::CallFunction(CameraManager, STR("GetFOVAngle"), &Fov, true);
        Utils::SetPropertyValue<float>(CaptureComponent, STR("FOVAngle"), Fov, true);

        // Without the backdrop the main view shows the world from the capture's own pose, under the pal.
        if (SaveManager::Get().Settings.bCameraBackdrop) AddCaptureBackdrop();
        // Framed from the mesh asset's reference-pose bounds, so the pose the pal is caught in changes nothing.
        FVector_UE5 At{0.0, 0.0, 0.0};
        Utils::CallFunction(TargetPal, STR("K2_GetActorLocation"), &At, true);
        const auto Framing = RestPoseBounds(TargetPal);
        const double MaxExtent = std::max({Framing.BoxExtent.X, Framing.BoxExtent.Y, Framing.BoxExtent.Z});
        CaptureDistance = std::clamp(MaxExtent * 2.8, 350.0, 3500.0);
        CaptureHeight = Framing.Origin.Z - At.Z;
        SetUpStudioLights(Set);
        // The rig's studio walls would close in the main view, which sits where the capture camera does.
        for (const wchar_t* Wall : {STR("Cube"), STR("Cube1"), STR("Cube2"), STR("Cube3"), STR("Cube4"), STR("Cube5")}) {
            UObject* Mesh = nullptr;
            Utils::GetPropertyValue<UObject*>(Set, Wall, Mesh, true);
            struct { bool bNewHidden; bool bPropagateToChildren; } Hide{true, false};
            if (Mesh) Utils::CallFunction(Mesh, STR("SetHiddenInGame"), &Hide, true);
        }

        if (!AddRotateAction()) DP_LOG(Warning, "[Capture] the rotate action row could not be added");
        else if (S->Window) S->Window->AddBarAction(Utils::WStringToString(kRotateAction));
        CapturedPal = TargetPal;
        HeldPal = Utils::Held(TargetPal);
        CaptureSet = Set;
        PlaceCapture();
        // Effects such as wing blades face the main view; aim it along the capture, hidden behind the image.
        struct { UObject* ReturnValue; } Viewing{nullptr};
        Utils::CallFunction(CurrentPlayerController, STR("GetViewTarget"), &Viewing, true);
        CaptureViewReturn = Utils::Held(Viewing.ReturnValue);
        AimMainView(CaptureSet);
        if (SaveManager::Get().Settings.bCameraBackdrop) SetCaptureCVars(true);
        SwapCaptureMaterials(Set);
        DP_LOG(Verbose, "[Capture] showing {} at {}x{}, fov {:.1f}", TargetPal->GetName(), Pixels.X, Pixels.Y, Fov);
    }

    // An opaque dark image under Image_Captured, so the world stays hidden where the capture drew nothing.
    void UIManager::AddCaptureBackdrop() {
        UObject* Captured = nullptr;
        UObject* Tree = nullptr;
        Utils::GetPropertyValue<UObject*>(CaptureWidget, STR("Image_Captured"), Captured, true);
        Utils::GetPropertyValue<UObject*>(CaptureWidget, STR("WidgetTree"), Tree, true);
        struct { UObject* ReturnValue; } Parent{nullptr};
        if (Captured) Utils::CallFunction(Captured, STR("GetParent"), &Parent, true);
        auto* ImageClass = PalCore::FindObject<UClass>(STR("/Script/UMG.Image"));
        if (!Parent.ReturnValue || !Tree || !ImageClass) {
            DP_LOG(Warning, "[Capture] no panel holds Image_Captured");
            return;
        }
        const auto PanelClass = Parent.ReturnValue->GetClassPrivate()->GetName();
        if (PanelClass != STR("CanvasPanel")) {
            DP_LOG(Warning, "[Capture] Image_Captured sits in a {}; no backdrop", PanelClass);
            return;
        }
        // The menus' dark teal under their grid, as the Tips page.
        const auto Fill = [&](float R, float G, float B, float A, UObject* Material, std::int32_t Order) {
            FStaticConstructObjectParameters Made{ImageClass, Tree};
            UObject* Layer = UObjectGlobals::StaticConstructObject(Made);
            if (!Layer) return;
            if (Material) {
                // A tile at its own size, repeated across the screen.
                struct { UObject* Texture; } Brush{Material};
                Utils::CallFunction(Layer, STR("SetBrushFromTexture"), &Brush, true);
                if (auto* BrushProp = static_cast<FStructProperty*>(Utils::GetProperty(Layer, STR("Brush"), true))) {
                    std::uint8_t* At = BrushProp->ContainerPtrToValuePtr<std::uint8_t>(Layer);
                    auto* BrushStruct = const_cast<UStruct*>(static_cast<const UStruct*>(BrushProp->GetStruct()));
                    if (FProperty* Tiling = BrushStruct->GetPropertyByNameInChain(STR("Tiling"))) *Tiling->ContainerPtrToValuePtr<std::uint8_t>(At) = 3;
                    Utils::CallFunction(Layer, STR("SetBrush"), At, true);
                }
            }
            struct { float R, G, B, A; } Colour{R, G, B, A};
            Utils::CallFunction(Layer, STR("SetColorAndOpacity"), &Colour, true);
            struct { UObject* Content; UObject* ReturnValue; } Added{Layer, nullptr};
            Utils::CallFunction(Parent.ReturnValue, STR("AddChild"), &Added, true);
            if (!Added.ReturnValue) return;
            struct { double MinX, MinY, MaxX, MaxY; } Anchors{0.0, 0.0, 1.0, 1.0};
            Utils::CallFunction(Added.ReturnValue, STR("SetAnchors"), &Anchors, true);
            struct { float Left, Top, Right, Bottom; } Offsets{0.0f, 0.0f, 0.0f, 0.0f};
            Utils::CallFunction(Added.ReturnValue, STR("SetOffsets"), &Offsets, true);
            struct { std::int32_t InZOrder; } Under{Order};
            Utils::CallFunction(Added.ReturnValue, STR("SetZOrder"), &Under, true);
        };
        // Under both, a blur of the world behind.
        if (auto* BlurClass = PalCore::FindObject<UClass>(STR("/Script/UMG.BackgroundBlur"))) {
            FStaticConstructObjectParameters Made{BlurClass, Tree};
            if (UObject* Blur = UObjectGlobals::StaticConstructObject(Made)) {
                struct { float InStrength; } Strength{kBackdropBlur};
                Utils::CallFunction(Blur, STR("SetBlurStrength"), &Strength, true);
                struct { UObject* Content; UObject* ReturnValue; } Added{Blur, nullptr};
                Utils::CallFunction(Parent.ReturnValue, STR("AddChild"), &Added, true);
                if (Added.ReturnValue) {
                    struct { double MinX, MinY, MaxX, MaxY; } Anchors{0.0, 0.0, 1.0, 1.0};
                    Utils::CallFunction(Added.ReturnValue, STR("SetAnchors"), &Anchors, true);
                    struct { float Left, Top, Right, Bottom; } Offsets{0.0f, 0.0f, 0.0f, 0.0f};
                    Utils::CallFunction(Added.ReturnValue, STR("SetOffsets"), &Offsets, true);
                    struct { std::int32_t InZOrder; } Under{-3};
                    Utils::CallFunction(Added.ReturnValue, STR("SetZOrder"), &Under, true);
                }
            }
        }
        // A little of the world shows through.
        Fill(0.006f, 0.022f, 0.03f, kBackdropOpacity, nullptr, -2);
        UObject* Grid = static_cast<UObject*>(Utils::LoadAssetSafely(STR("/Game/Pal/Texture/UI/Main_Menu/T_prt_option_note_grid.T_prt_option_note_grid")));
        if (Grid) Fill(1.0f, 1.0f, 1.0f, 0.35f, Grid, -1);
        else DP_LOG(Warning, "[Capture] the menu grid did not load");
    }

    // Console variables held for the capture's lifetime: a cheap hidden main view.
    void UIManager::SetCaptureCVars(bool bOn) {
        UObject* Library = PalCore::FindObject<UObject>(STR("/Script/Engine.Default__KismetSystemLibrary"));
        if (!Library || !CurrentPlayerController) return;
        const auto Read = [&](const wchar_t* Name) {
            float Value = 0.0f;
            CallNamed(Library, STR("GetConsoleVariableFloatValue"), [&](const auto& At) {
                if (auto* Into = At(STR("VariableName"))) new (Into) FString(Name);
            }, [&](const auto& At) {
                if (auto* From = At(STR("ReturnValue"))) Value = *reinterpret_cast<float*>(From);
            });
            return Value;
        };
        const auto Write = [&](const wchar_t* Name, float Value) {
            const std::wstring Command = std::format(L"{} {:g}", Name, Value);
            CallNamed(Library, STR("ExecuteConsoleCommand"), [&](const auto& At) {
                if (auto* Into = At(STR("WorldContextObject"))) *reinterpret_cast<UObject**>(Into) = CurrentPlayerController;
                if (auto* Into = At(STR("Command"))) new (Into) FString(Command.c_str());
            });
            DP_LOG(Verbose, "[Capture] {}", Command);
        };
        struct Held { const wchar_t* Name; float Value; };
        static constexpr Held kHeld[] = {{STR("r.ScreenPercentage"), kHiddenViewPercent}};
        if (bOn) {
            if (!SavedCVars.empty()) return;
            for (const Held& Each : kHeld) {
                SavedCVars.emplace_back(Each.Name, Read(Each.Name));
                Write(Each.Name, Each.Value);
            }
        } else {
            for (const auto& [Name, Value] : SavedCVars) Write(Name.c_str(), Value);
            SavedCVars.clear();
        }
    }

    void UIManager::AimMainView(UObject* Target) {
        if (!CurrentPlayerController || !Utils::IsObjectValid(CurrentPlayerController) || !Target) return;
        CallNamed(CurrentPlayerController, STR("SetViewTargetWithBlend"), [&](const auto& At) {
            if (auto* Into = At(STR("NewViewTarget"))) *reinterpret_cast<UObject**>(Into) = Target;
        });
    }

    // The viewer swaps some world materials for capture-ready ones; do the same on the live pal while it is captured.
    void UIManager::SwapCaptureMaterials(UObject* Set) {
        using Overrides = TMap<UObject*, UObject*>;
        FProperty* Prop = Set ? Utils::GetProperty(Set, STR("OverrideMaterialMap"), true) : nullptr;
        UObject* Mesh = nullptr;
        Utils::GetPropertyValue<UObject*>(TargetPal, STR("Mesh"), Mesh, true);
        if (!Prop || !Mesh) return;
        Overrides& Map = *Prop->ContainerPtrToValuePtr<Overrides>(Set);
        std::int32_t Count = 0;
        Utils::CallFunction(Mesh, STR("GetNumMaterials"), &Count, true);
        for (std::int32_t Slot = 0; Slot < Count; ++Slot) {
            struct { std::int32_t ElementIndex; UObject* ReturnValue; } Got{Slot, nullptr};
            Utils::CallFunction(Mesh, STR("GetMaterial"), &Got, true);
            UObject* Override = nullptr;
            for (UObject* Each = Got.ReturnValue; Each && !Override; ) {
                for (auto& Pair : Map) {
                    if (Pair.Key == Each) Override = Pair.Value;
                }
                UObject* Parent = nullptr;
                if (!Utils::GetPropertyValue<UObject*>(Each, STR("Parent"), Parent, true) || Parent == Each) break;
                Each = Parent;
            }
            if (!Override) continue;
            DP_LOG(Verbose, "[Capture] slot {} uses {}", Slot, Override->GetName());
            CallNamed(Mesh, STR("CreateDynamicMaterialInstance"), [&](const auto& At) {
                if (auto* Into = At(STR("ElementIndex"))) *reinterpret_cast<std::int32_t*>(Into) = Slot;
                if (auto* Into = At(STR("SourceMaterial"))) *reinterpret_cast<UObject**>(Into) = Override;
            }, [&](const auto& At) {
                UObject* Made = nullptr;
                if (auto* From = At(STR("ReturnValue"))) Made = *reinterpret_cast<UObject**>(From);
                if (!Made) return;
                struct { UObject* Source; bool bQuickParametersOnly; } Copy{Got.ReturnValue, false};
                Utils::CallFunction(Made, STR("K2_CopyMaterialInstanceParameters"), &Copy, true);
            });
            CaptureMaterials.emplace_back(Slot, Got.ReturnValue);
        }
    }

    void UIManager::RestoreCaptureMaterials() {
        UObject* Mesh = nullptr;
        if (UObject* Pal = HeldPal.Get()) Utils::GetPropertyValue<UObject*>(Pal, STR("Mesh"), Mesh, true);
        for (const auto& [Slot, Material] : CaptureMaterials) {
            if (!Mesh || !Material || !Utils::IsObjectValid(Material)) continue;
            struct { std::int32_t ElementIndex; UObject* Material; } Put{Slot, Material};
            Utils::CallFunction(Mesh, STR("SetMaterial"), &Put, true);
        }
        CaptureMaterials.clear();
    }

    // The viewer's three lights, set as a key, fill and rim around the pal's centre at the framing's distance, each
    // scaled from its own distance to the viewer's pal spot by the inverse square, so a pal of any size gets the
    // viewer's look.
    void UIManager::SetUpStudioLights(UObject* Set) {
        StudioLights.clear();
        FVector_UE5 Spot{0.0, 0.0, 0.0};
        UObject* ViewerMesh = nullptr;
        Utils::GetPropertyValue<UObject*>(Set, STR("SkeletalMesh"), ViewerMesh, true);
        if (ViewerMesh) Utils::CallFunction(ViewerMesh, STR("K2_GetComponentLocation"), &Spot, true);
        // Camera frame: back toward the camera, right, up.
        struct Place { const wchar_t* Name; double Back, Right, Up; };
        static constexpr Place kPlaces[] = {{STR("RectLight"), 0.7, 0.45, 0.55}, {STR("PointLight_1"), 0.7, -0.6, 0.1},
                                            {STR("PointLight_2"), -0.8, -0.2, 0.55}};
        const double Reach = CaptureDistance * kStudioReach;
        for (const Place& Each : kPlaces) {
            UObject* Light = nullptr;
            Utils::GetPropertyValue<UObject*>(Set, Each.Name, Light, true);
            if (!Light) continue;
            // World positions, read before the rig first moves: the light's reach in the viewer's own layout.
            FVector_UE5 Rel{0.0, 0.0, 0.0};
            Utils::CallFunction(Light, STR("K2_GetComponentLocation"), &Rel, true);
            double Designed = std::hypot(Rel.X - Spot.X, Rel.Y - Spot.Y, Rel.Z - Spot.Z);
            if (Designed < 1.0) Designed = kStudioDesignedReach;
            float Intensity = 0.0f;
            Utils::GetPropertyValue<float>(Light, STR("Intensity"), Intensity, true);
            struct { float NewIntensity; } Bright{static_cast<float>(Intensity * std::pow(Reach / Designed, 2.0))};
            Utils::CallFunction(Light, STR("SetIntensity"), &Bright, true);
            struct { float NewRadius; } Radius{static_cast<float>(Reach * 3.0)};
            Utils::CallFunction(Light, STR("SetAttenuationRadius"), &Radius, true);
            const double Length = std::hypot(Each.Back, Each.Right, Each.Up);
            StudioLights.push_back({Light, Each.Back / Length * Reach, Each.Right / Length * Reach, Each.Up / Length * Reach});
        }
    }

    void UIManager::PlaceStudioLights(double X, double Y, double Z, double YawDegrees) {
        const double Turn = YawDegrees * std::numbers::pi / 180.0;
        const double Fx = std::cos(Turn), Fy = std::sin(Turn);
        for (const StudioLight& Each : StudioLights) {
            if (!Each.Light || !Utils::IsObjectValid(Each.Light)) continue;
            const FVector_UE5 Where{X - Fx * Each.Back - Fy * Each.Right, Y - Fy * Each.Back + Fx * Each.Right, Z + Each.Up};
            const double Dx = X - Where.X, Dy = Y - Where.Y, Dz = Z - Where.Z;
            const FRotator_UE5 Facing{std::atan2(Dz, std::hypot(Dx, Dy)) * 180.0 / std::numbers::pi, std::atan2(Dy, Dx) * 180.0 / std::numbers::pi, 0.0};
            CallNamed(Each.Light, STR("K2_SetWorldLocationAndRotation"), [&](const auto& At) {
                if (auto* Into = At(STR("NewLocation"))) *reinterpret_cast<FVector_UE5*>(Into) = Where;
                if (auto* Into = At(STR("NewRotation"))) *reinterpret_cast<FRotator_UE5*>(Into) = Facing;
                if (auto* Into = At(STR("bTeleport"))) *Into = 1;
            });
        }
    }

    static std::wstring EntryLabel(UObject* Entry) {
        UObject* Label = nullptr;
        Utils::GetPropertyValue<UObject*>(Entry, STR("Text_ActionName"), Label, true);
        std::wstring Text;
        if (Label) CallNamed(Label, STR("GetText"), [](const auto&) {}, [&](const auto& At) {
            if (auto* From = At(STR("ReturnValue"))) Text = reinterpret_cast<FText*>(From)->ToString();
        });
        return Text;
    }

    // The bar draws an entry's icon from its key, again on each hover; the rotate entry gets the drag guide over it.
    // The bar pools its entries, so the one held is checked by its label, and the slow search over every object runs
    // only when it is lost.
    // The bar that lists an entry: the entry sits in the widget tree of the bar's owner, WBP_PalActionBar.
    static UObject* BarOf(UObject* Entry) {
        UObject* Tree = Entry ? Entry->GetOuterPrivate() : nullptr;
        UObject* Owner = Tree ? Tree->GetOuterPrivate() : nullptr;
        UObject* Bar = nullptr;
        if (Owner && Utils::IsObjectValid(Owner)) Utils::GetPropertyValue<UObject*>(Owner, STR("CommonBoundActionBar_33"), Bar, true);
        return Bar && Utils::IsObjectValid(Bar) && Bar->GetClassPrivate()->GetFunctionByNameInChain(STR("GetAllEntries")) ? Bar : nullptr;
    }

    // The bar pools its entries and a dropped one keeps its label; only the bar's live entries count.
    static bool IsLiveEntry(UObject* Entry) {
        UObject* Bar = BarOf(Entry);
        if (!Bar) return true;
        struct { TArray<UObject*> ReturnValue; } Live{};
        Utils::CallFunction(Bar, STR("GetAllEntries"), &Live, true);
        for (UObject* Each : Live.ReturnValue) if (Each == Entry) return true;
        return false;
    }

    void UIManager::KeepRotateIcon() {
        const auto Now = std::chrono::steady_clock::now();
        // The bar and its entries go with the menus that hold them, so both are read through their slots.
        UObject* RotateEntry = HeldRotateEntry.Get();
        UObject* RotateBar = HeldRotateBar.Get();
        UObject* const Was = RotateEntry;
        if (Now - LastRotateCheck >= std::chrono::milliseconds(250)) {
            LastRotateCheck = Now;
            if (RotateEntry && (!Utils::IsObjectValid(RotateEntry) || EntryLabel(RotateEntry) != STR("Rotate") || !IsLiveEntry(RotateEntry))) RotateEntry = nullptr;
        }
        // Once the bar is known its live entries are read each frame until the rotate one shows; only the first
        // find goes through the slow search over every object.
        if (!RotateEntry && RotateBar && Utils::IsObjectValid(RotateBar)) {
            struct { TArray<UObject*> ReturnValue; } Live{};
            Utils::CallFunction(RotateBar, STR("GetAllEntries"), &Live, true);
            for (UObject* Each : Live.ReturnValue) {
                if (Each && Utils::IsObjectValid(Each) && EntryLabel(Each) == STR("Rotate")) RotateEntry = Each;
            }
        }
        if (!RotateEntry && (!RotateBar || !Utils::IsObjectValid(RotateBar)) && Now - LastRotateSearch > std::chrono::seconds(1)) {
            LastRotateSearch = Now;
            std::vector<UObject*> Entries;
            UObjectGlobals::FindAllOf(STR("WBP_PalActionBarContent_C"), Entries);
            int Found = 0;
            for (UObject* Each : Entries) {
                if (Each && !Each->HasAnyFlags(static_cast<EObjectFlags>(RF_ClassDefaultObject | RF_ArchetypeObject)) &&
                    EntryLabel(Each) == STR("Rotate")) {
                    ++Found;
                    if (IsLiveEntry(Each)) {
                        RotateEntry = Each;
                        RotateBar = BarOf(Each);
                    }
                }
            }
            DP_LOG(Verbose, "[Capture] rotate entries found: {} of {}, bar {}", Found, Entries.size(), RotateBar ? STR("known") : STR("unknown"));
        }
        // A hover redraws the icon from the key before it is drawn over again, so the entry takes no hover.
        // ESlateVisibility: Visible 0, HitTestInvisible 3.
        if (Was != RotateEntry) {
            std::uint8_t Shown = 0;
            if (Was && Utils::IsObjectValid(Was)) Utils::CallFunction(Was, STR("SetVisibility"), &Shown, true);
            Shown = 3;
            if (RotateEntry) Utils::CallFunction(RotateEntry, STR("SetVisibility"), &Shown, true);
        }
        HeldRotateEntry = Utils::Held(RotateEntry);
        HeldRotateBar = Utils::Held(RotateBar);
        if (!RotateEntry) return;

        if (!RotateTexture || !Utils::IsObjectValid(RotateTexture)) {
            RotateTexture = static_cast<UObject*>(Utils::LoadAssetSafely(STR("/Game/Pal/Texture/UI/KeyGuide/mouse/T_MenuKeyGuide_MouseButtonLeft_RightLeft.T_MenuKeyGuide_MouseButtonLeft_RightLeft")));
            RotateBrush.clear();
        }
        UObject* const Texture = RotateTexture;
        if (RotateBrush.empty()) {
            UObject* Library = PalCore::FindObject<UObject>(STR("/Script/UMG.Default__WidgetBlueprintLibrary"));
            if (Texture && Library) CallNamed(Library, STR("MakeBrushFromTexture"), [&](const auto& At) {
                if (auto* Into = At(STR("Texture"))) *reinterpret_cast<UObject**>(Into) = Texture;
            }, [&](const auto& At) {
                if (auto* From = At(STR("ReturnValue"))) RotateBrush.assign(From, From + 0xD0);
            });
        }
        UObject* Icon = nullptr;
        Utils::GetPropertyValue<UObject*>(RotateEntry, STR("InputActionWidget"), Icon, true);
        if (!Icon || RotateBrush.empty()) return;
        // FSlateBrush's resource sits at a fixed place; read through its property to compare with the drag guide.
        auto* BrushStruct = PalCore::FindObject<UStruct>(STR("/Script/SlateCore.SlateBrush"));
        FProperty* Resource = BrushStruct ? BrushStruct->GetPropertyByNameInChain(STR("ResourceObject")) : nullptr;
        UObject* Showing = nullptr;
        FProperty* ImageSize = BrushStruct ? BrushStruct->GetPropertyByNameInChain(STR("ImageSize")) : nullptr;
        CallNamed(Icon, STR("GetIcon"), [](const auto&) {}, [&](const auto& At) {
            auto* From = At(STR("ReturnValue"));
            if (From && Resource) Showing = *Resource->ContainerPtrToValuePtr<UObject*>(From);
            // The drag guide takes the key icon's size, which the bar's height is set by.
            if (From && ImageSize && Showing != Texture && ImageSize->GetOffset_Internal() + ImageSize->GetSize() <= static_cast<int32_t>(RotateBrush.size()))
                std::memcpy(RotateBrush.data() + ImageSize->GetOffset_Internal(), From + ImageSize->GetOffset_Internal(), ImageSize->GetSize());
        });
        // The bar can redraw the icon without changing what GetIcon reports, so a newly found entry is drawn over regardless.
        if (Showing == Texture && Was == RotateEntry) return;
        CallNamed(Icon, STR("OverrideImage"), [&](const auto& At) {
            if (auto* Into = At(STR("OverrideBrush"))) std::memcpy(Into, RotateBrush.data(), RotateBrush.size());
        });
    }

    void UIManager::StopCapture() {
        StudioLights.clear();
        if (S && S->Window) S->Window->RemoveBarAction(Utils::WStringToString(kRotateAction));
        if (UObject* RotateEntry = HeldRotateEntry.Get()) {
            std::uint8_t Shown = 0;
            Utils::CallFunction(RotateEntry, STR("SetVisibility"), &Shown, true);
        }
        HeldRotateEntry = {};
        RestoreCaptureMaterials();
        for (const auto& [Held, Bits] : CaptureChannels) {
            UObject* Part = Held.Get();
            if (!Part) continue;
            struct { bool bChannel0; bool bChannel1; bool bChannel2; } Back{(Bits & 1) != 0, (Bits & 2) != 0, (Bits & 4) != 0};
            Utils::CallFunction(Part, STR("SetLightingChannels"), &Back, true);
        }
        CaptureChannels.clear();
        if (CaptureSet) {
            UObject* Back = CaptureViewReturn.Get() ? CaptureViewReturn.Get() : CurrentPlayerController;
            AimMainView(Back);
            SetCaptureCVars(false);
        }
        CaptureSet = nullptr;
        CaptureViewReturn = {};
        if (CaptureWidget && Utils::IsObjectValid(CaptureWidget)) {
            Utils::CallFunction(CaptureWidget, STR("Finalize"), nullptr, true);
            Utils::CallFunction(CaptureWidget, STR("RemoveFromParent"), nullptr, true);
        }
        CaptureWidget = nullptr;
        CaptureComponent = nullptr;
        CapturedPal = nullptr;
        HeldPal = {};
    }

    void UIManager::PlaceCapture() {
        if (!CaptureComponent || !Utils::IsObjectValid(CaptureComponent) || !TargetPal) return;

        FVector_UE5 At{0.0, 0.0, 0.0};
        Utils::CallFunction(TargetPal, STR("K2_GetActorLocation"), &At, true);
        const double Distance = CaptureDistance;
        float Fov = 90.0f;
        Utils::GetPropertyValue<float>(CaptureComponent, STR("FOVAngle"), Fov, true);
        const double Side = CentredSideOffset(InspectorRightEdge(CurrentPlayerController), Distance, Fov);
        const auto& Settings = SaveManager::Get().Settings;
        double Yaw = Settings.CameraRotation;
        if (Settings.bRelativeCamera) {
            FRotator_UE5 Facing{0.0, 0.0, 0.0};
            Utils::CallFunction(TargetPal, STR("K2_GetActorRotation"), &Facing, true);
            Yaw += Facing.Yaw;
        }
        const OrbitPose Pose = OrbitView(At.X, At.Y, At.Z + CaptureHeight, Distance, Yaw, Side);

        struct { UObject* ReturnValue; } Owner{nullptr};
        Utils::CallFunction(CaptureComponent, STR("GetOwner"), &Owner, true);
        CallNamed(Owner.ReturnValue, STR("K2_SetActorLocationAndRotation"), [&](const auto& At) {
            if (auto* Into = At(STR("NewLocation"))) *reinterpret_cast<FVector_UE5*>(Into) = {Pose.X, Pose.Y, Pose.Z};
            if (auto* Into = At(STR("NewRotation"))) *reinterpret_cast<FRotator_UE5*>(Into) = {Pose.Pitch, Pose.Yaw, Pose.Roll};
            if (auto* Into = At(STR("bTeleport"))) *Into = 1;
        });
        CallNamed(CaptureComponent, STR("K2_SetWorldLocationAndRotation"), [&](const auto& At) {
            if (auto* Into = At(STR("NewLocation"))) *reinterpret_cast<FVector_UE5*>(Into) = {Pose.X, Pose.Y, Pose.Z};
            if (auto* Into = At(STR("NewRotation"))) *reinterpret_cast<FRotator_UE5*>(Into) = {Pose.Pitch, Pose.Yaw, Pose.Roll};
            if (auto* Into = At(STR("bTeleport"))) *Into = 1;
        });
        PlaceStudioLights(At.X, At.Y, At.Z + CaptureHeight, Pose.Yaw);
        Utils::CallFunction(CaptureComponent, STR("CaptureScene"), nullptr, true);
        KeepRotateIcon();
    }

    void UIManager::UpdateTarget() {
        TargetPal = nullptr;
        TargetInstanceID = L"";
        TargetCharID = L"";

        if (!CurrentPlayerController) return;

        UObject* PlayerPawn = nullptr;
        Utils::CallFunction(CurrentPlayerController, STR("K2_GetPawn"), &PlayerPawn);
        if (!PlayerPawn) return;

        struct { FVector_UE5 Location; FRotator_UE5 Rotation; } ViewPointParams;
        Utils::CallFunction(CurrentPlayerController, STR("GetPlayerViewPoint"), &ViewPointParams);
        
        FVector_UE5 CameraLoc = ViewPointParams.Location;
        FRotator_UE5 CameraRot = ViewPointParams.Rotation;

        double PitchRad = CameraRot.Pitch * 0.01745329251; 
        double YawRad = CameraRot.Yaw * 0.01745329251;
        double CosPitch = std::cos(PitchRad);

        FVector_UE5 CameraForward{
            std::cos(YawRad) * CosPitch,
            std::sin(YawRad) * CosPitch,
            std::sin(PitchRad)
        };

        std::vector<UObject*> AllPals;
        UObjectGlobals::FindAllOf(STR("PalCharacter"), AllPals);

        UObject* aimedPal = nullptr;
        double highestDot = -1.0;
        UObject* closestPal = nullptr;
        double closestDistSq = 999999999.0;

        for (UObject* Pal : AllPals) {
            if (Pal == PlayerPawn || !Utils::IsObjectValid(Pal)) continue;

            bool bHidden = false;
            Utils::GetPropertyValue<bool>(Pal, STR("bHidden"), bHidden, true);
            bool bBeingDestroyed = false;
            Utils::GetPropertyValue<bool>(Pal, STR("bActorIsBeingDestroyed"), bBeingDestroyed, true);

            if (bHidden || bBeingDestroyed) continue;

            struct { FVector_UE5 RetVal; } PalLocParams;
            Utils::CallFunction(Pal, STR("K2_GetActorLocation"), &PalLocParams);
            FVector_UE5 PalLoc = PalLocParams.RetVal;

            FVector_UE5 Dir{ PalLoc.X - CameraLoc.X, PalLoc.Y - CameraLoc.Y, PalLoc.Z - CameraLoc.Z };
            double distSq = (Dir.X * Dir.X) + (Dir.Y * Dir.Y) + (Dir.Z * Dir.Z);
            double dist = std::sqrt(distSq);

            if (dist > 5000.0) continue;

            FVector_UE5 DirNorm{ Dir.X / dist, Dir.Y / dist, Dir.Z / dist };
            double dot = CameraForward.X * DirNorm.X + CameraForward.Y * DirNorm.Y + CameraForward.Z * DirNorm.Z;

            if (dot >= 0.80 && dot > highestDot) {
                highestDot = dot;
                aimedPal = Pal;
            }

            if (distSq < closestDistSq) {
                closestDistSq = distSq;
                closestPal = Pal;
            }
        }

        TargetPal = aimedPal ? aimedPal : closestPal;

        if (TargetPal) {
            UObject* ParamComp = nullptr;
            Utils::GetPropertyValue(TargetPal, STR("CharacterParameterComponent"), ParamComp);
            if (!ParamComp) return;

            UObject* IndivParam = nullptr;
            Utils::GetPropertyValue(ParamComp, STR("IndividualParameter"), IndivParam);
            if (!IndivParam) return;

            FPalInstanceID IDStruct;
            if (Utils::GetPropertyValue(IndivParam, STR("IndividualId"), IDStruct)) {
                TargetInstanceID = Utils::GuidToWString(IDStruct.InstanceId);
            }

            UObject* PalUtil = PalCore::FindObject<UObject>(STR("/Script/Pal.Default__PalUtility"));
            struct { UObject* Char; FName RetVal; } CharIDParams{TargetPal, FName()};
            if (PalUtil) Utils::CallFunction(PalUtil, STR("GetCharacterIDFromCharacter"), &CharIDParams);
            TargetCharID = PalProcessor::Get().StripCharacterPrefix(CharIDParams.RetVal.ToString());
        }
    }


    void UIManager::ApplySize(double NewValue) {
        LastObservedSize = NewValue;

        PalPersistData* p = SaveManager::Get().GetPersistData(TargetInstanceID);
        if (p) {
            p->SizeMultiplier = NewValue;
            SaveManager::Get().SetPersistData(TargetInstanceID, *p, false); // <--- Pass false (memory only)

            if (TargetPal && Utils::IsObjectValid(TargetPal)) {
                UObject* MeshComp = nullptr;
                Utils::CallFunction(TargetPal, STR("GetMainMesh"), &MeshComp);
                if (MeshComp && Utils::IsObjectValid(MeshComp)) {
                    UClass* CharClass = TargetPal->GetClassPrivate();
                    if (CharClass) {
                        UObject* CDO = CharClass->GetClassDefaultObject();
                        UObject* VanillaMesh = nullptr;
                        if (CDO) Utils::GetPropertyValue<UObject*>(CDO, STR("Mesh"), VanillaMesh);
                        
                        FVector_UE5 BaseScale{ 1.0, 1.0, 1.0 };
                        if (VanillaMesh) {
                            FVector_UE5 CDOScale{ 1.0, 1.0, 1.0 };
                            if (Utils::GetPropertyValue<FVector_UE5>(VanillaMesh, STR("RelativeScale3D"), CDOScale)) {
                                if (CDOScale.X > 0.001 && CDOScale.Y > 0.001 && CDOScale.Z > 0.001) BaseScale = CDOScale;
                            }
                        }

                        if (NewValue <= 0.001) NewValue = 1.0;
                        FVector_UE5 FinalMeshScale{ BaseScale.X * NewValue, BaseScale.Y * NewValue, BaseScale.Z * NewValue };

                        Utils::SetPropertyValue<FVector_UE5>(MeshComp, STR("DefaultScale3D"), FinalMeshScale);
                        struct { FVector_UE5 NewScale3D; } ScaleParams{ FinalMeshScale };
                        Utils::CallFunction(MeshComp, STR("SetRelativeScale3D"), &ScaleParams);
                    }
                }
            }
        }
    }

    void UIManager::ApplyMorph(const std::wstring& MorphName, double NewValue) {
        PalPersistData* p = SaveManager::Get().GetPersistData(TargetInstanceID);
        if (p) {
            p->MorphSet[MorphName] = NewValue;
            SaveManager::Get().SetPersistData(TargetInstanceID, *p, false); // <--- Pass false (memory only)
            
            UObject* MeshComp = nullptr;
            Utils::CallFunction(TargetPal, STR("GetMainMesh"), &MeshComp);
            if (MeshComp) {
                struct { FName MorphTargetName; float Value; bool bRemoveZeroWeight; } MorphParams{
                    FName(MorphName.c_str(), FNAME_Add), static_cast<float>(NewValue), false
                };
                Utils::CallFunction(MeshComp, STR("SetMorphTarget"), &MorphParams);
            }
        }
    }

    void UIManager::Attach(PalUI::Client::Connection* InUI) {
        UI = InUI;
    }

    void UIManager::Detach() {
        if (S->Window) Close();
        S->Choice.reset();
        S->Choices.clear();
        UI = nullptr;
    }

    bool UIManager::ShowChoice(const std::wstring& Message, std::function<void(bool)> OnResult) {
        if (!UI) return false;
        S->Choices.emplace_back(Message, std::move(OnResult));
        if (!S->Choice || !S->Choice->IsPending()) ShowNextChoice();
        return true;
    }

    // The next dialog waits for Tick, since a dialog cannot go while its own handler runs.
    void UIManager::ShowNextChoice() {
        if (!UI || S->Choices.empty()) return;
        auto [Message, OnResult] = std::move(S->Choices.front());
        S->Choices.pop_front();
        S->Choice.emplace(*UI);
        S->Choice->Show(Utils::WStringToString(Message), PalUI::Client::DialogKind::OkCancel, std::move(OnResult));
    }

    void UIManager::OnSettingsReloaded() {
        if (!S->Window) return;
        const auto& Settings = SaveManager::Get().Settings;
        if (Settings.bFocusPal && !bIsPalCameraActive) EnablePalCamera();
        else if (!Settings.bFocusPal && bIsPalCameraActive) DisablePalCamera();
        else if (bIsPalCameraActive) UpdatePalCameraRotation(Settings.CameraRotation);
        bNeedsRefresh = true;
        bPrefsStale = true;
    }

    bool UIManager::IsMenuOpen() const {
        return S->Window && S->Window->IsOpen();
    }

    void UIManager::WarnMissing() {
        if (bWarnedMissing) return;
        bWarnedMissing = true;
        NotificationManager::Get().EnqueueToast(L"The DynamicPals menu needs the PalUI mod", EPalLogPriority::Important, EPalLogContentToneType::Negative);
    }

    PalUI::Client::Row UIManager::Built(PalUI::Client::Row Row, const char* Kind) {
        if (!Row.IsValid() && LoggedKinds.insert(Kind).second) {
            DP_LOG(Warning, "PalUI could not build a {} row.", Utils::StringToWString(Kind));
        }
        return Row;
    }

    void UIManager::Toggle(RC::Unreal::UObject* PlayerController) {
        if (!UI) {
            WarnMissing();
            return;
        }
        if (IsMenuOpen()) {
            Close();
            return;
        }
        CurrentPlayerController = PlayerController;
        Open();
    }

    bool UIManager::Open() {
        UpdateTarget();
        
        if (!CurrentPlayerController) {
            EnqueueUIToast(L"Player controller not found. Cannot switch camera.", 2, 1);
            return false;
        }

        if (!TargetPal) {
            EnqueueUIToast(L"No valid Pal found in range!", 2, 1);
            return false; 
        }

        S->Window.emplace(*UI);
        S->Window->SetSize(kMenuWidth, kMenuHeight);
        // Pinned left as the original menu was, so the pal stays in view.
        S->Window->SetPlacement(kMenuPlacement);
        S->Window->SetShowsCloseButton(false);
        S->bRotationLocked = false;
        if (!S->Window->Open()) {
            S->Window.reset();
            DP_LOG(Warning, "PalUI did not open the menu window; is the PalUI mod enabled?");
            WarnMissing();
            return false;
        }

        RC::Unreal::UFunction* GetViewTargetFunc = CurrentPlayerController->GetFunctionByNameInChain(STR("GetViewTarget")); 
        if (GetViewTargetFunc) {
            alignas(8) uint8_t Params[32] = {0};
            Utils::SafeProcessEvent(CurrentPlayerController, GetViewTargetFunc, Params);
            FProperty* RetProp = GetViewTargetFunc->GetPropertyByNameInChain(STR("ReturnValue"));
            if (RetProp) OriginalViewTarget = *RetProp->ContainerPtrToValuePtr<UObject*>(Params);
        }

        if (!OriginalViewTarget) {
            struct { RC::Unreal::UObject* ReturnValue; } GetPawnParams{nullptr};
            Utils::CallFunction(CurrentPlayerController, STR("K2_GetPawn"), &GetPawnParams, true);
            OriginalViewTarget = GetPawnParams.ReturnValue;
        }

        if (SaveManager::Get().Settings.bFocusPal) {
            EnablePalCamera();
        }
        if (SaveManager::Get().Settings.bHideHUD) {
            SetGameHUDVisible(CurrentPlayerController, false);
            S->bHUDHidden = true;
        }

        Fill();
        bWasOpen = true;
        return true;
    }

    void UIManager::Close() {
        if (S->Window) S->Window->Close();
        OnClosed();
    }

    void UIManager::OnClosed() {
        if (InputManager::Get().IsCapturing()) {
            InputManager::Get().CancelCapture();
        }
        FlushPendingSave();

        DisablePalCamera();
        OriginalViewTarget = nullptr;
        bIsPalCameraActive = false;
        if (S->bHUDHidden) {
            SetGameHUDVisible(CurrentPlayerController, true);
            S->bHUDHidden = false;
        }

        TargetPal = nullptr;
        TargetInstanceID = L"";
        TargetCharID = L"";
        bNeedsRefresh = false;
        bWasOpen = false;
        LastObservedSize = -999.0;
        LastObservedLabel = L"";

        S->CaptureRow = {};
        S->MenuBindRow = {};
        S->RerollBindRow = {};
        S->PackRows.clear();
        S->PackConfigs.clear();
        S->Settings = {};
        S->Prefs = {};
        S->bCloseRequested = false;
        S->Window.reset();
    }

    bool UIManager::OnUObjectDeleted(RC::Unreal::UObject* Obj) {
        bool bFound = false;
        if (TargetPal == Obj) { TargetPal = nullptr; S->bCloseRequested = true; bFound = true; }
        if (OriginalViewTarget == Obj) { OriginalViewTarget = nullptr; bFound = true; }
        if (CurrentPlayerController == Obj) { CurrentPlayerController = nullptr; bFound = true; }
        return bFound;
    }

    void UIManager::CloseForUnload() {
        if (S->Window) Close();
        CurrentPlayerController = nullptr;
    }

    bool UIManager::IsTargetLocked() {
        PalPersistData* Persist = SaveManager::Get().GetPersistData(TargetInstanceID);
        return Persist && Persist->bIsManuallyLocked;
    }

    void UIManager::Fill() {
        S->Settings = S->Window->AddTab("Inspector");
        S->Prefs = S->Window->AddTab("Preferences");
        PalUI::Client::Page Footer = S->Window->Footer();
        Built(Footer.AddRule(), "Rule");
        AddActions(Footer);
        FillSettings();
        FillPreferences();

        // Escape cancels a key capture first; the close itself waits for Tick,
        // since the window cannot go while its own handler runs.
        S->Window->SetCancel([this]() {
            if (InputManager::Get().IsCapturing()) return;
            if (std::chrono::steady_clock::now() - CaptureEndedAt < std::chrono::milliseconds(250)) return;
            S->bCloseRequested = true;
        });

        S->bShownLocked = IsTargetLocked();
        const std::string Title = Utils::WStringToString(L"DYN PALS: " + TargetCharID);
        FillCorner();
        S->Window->SetPlainTitleBar(Title);
        S->Window->SetTitleIcon(S->bShownLocked ? kLockIcon : kUnlockedIcon);
        // The pal's title, actions and camera icons have nothing to act on in Preferences.
        S->Window->SetTabHandler([this](std::size_t Index) {
            const bool bPalTab = Index == 0;
            for (const auto Part : {PalUI::Client::WindowPart::TitleBar, PalUI::Client::WindowPart::Footer,
                                    PalUI::Client::WindowPart::Corner})
                S->Window->ShowPart(Part, bPalTab);
        });
        S->Window->SelectTab(0);
    }

    void UIManager::FillCorner() {
        PalUI::Client::Page Corner = S->Window->Corner();
        auto& Settings = SaveManager::Get().Settings;
        Built(Corner.AddIconCheck(kHUDIcon, Settings.bHideHUD, [this](bool bOn) {
            SaveManager::Get().Settings.bHideHUD = bOn;
            SaveManager::Get().SaveGlobal();
            SetGameHUDVisible(CurrentPlayerController, !bOn);
            S->bHUDHidden = bOn;
        }), "IconCheck").SetTooltip("Hide HUD");
        const PalUI::Client::Row Focus = Built(Corner.AddIconCheck(kFocusIcon, Settings.bFocusPal, [this](bool bOn) {
            SaveManager::Get().Settings.bFocusPal = bOn;
            SaveManager::Get().SaveWorldData();
            if (bOn) EnablePalCamera(); else DisablePalCamera();
        }), "IconCheck");
        Focus.SetTooltip("Focus Pal Camera");
        Focus.SetIconSize(kFocusIconSize);
        const PalUI::Client::Row Relative = Built(Corner.AddIconCheck(kRelativeIcon, Settings.bRelativeCamera, [this](bool bOn) {
            SaveManager::Get().Settings.bRelativeCamera = bOn;
            SaveManager::Get().SaveWorldData();
            UpdatePalCameraRotation(SaveManager::Get().Settings.CameraRotation);
        }), "IconCheck");
        Relative.SetTooltip("Relative Camera");
        Relative.SetIconSize(kRelativeIconSize);
        const PalUI::Client::Row Lock = Built(Corner.AddIconCheck(kLockIcon, S->bRotationLocked, [this](bool bOn) { S->bRotationLocked = bOn; }), "IconCheck");
        Lock.SetTooltip("Lock Rotation");
        Lock.SetIconSize(kLockIconSize);

        S->Window->SetScreenDrag([this](double DeltaX) {
            auto& Settings = SaveManager::Get().Settings;
            if (S->bRotationLocked || !Settings.bFocusPal) return;
            Settings.CameraRotation = TurnedRotation(Settings.CameraRotation, DeltaX);
            UpdatePalCameraRotation(Settings.CameraRotation);
            TriggerSaveDebounced();
            static std::chrono::steady_clock::time_point LastLogged;
            if (std::chrono::steady_clock::now() - LastLogged > std::chrono::seconds(1)) {
                LastLogged = std::chrono::steady_clock::now();
                DP_LOG(Normal, "[Drag] Camera rotation {:.1f}", Settings.CameraRotation);
            }
        });
    }

    // Captured digits are stored as "0".."9"; their FKeys are named "Zero".."Nine".
    static std::string FKeyName(const std::wstring& Key) {
        static constexpr const char* Digits[] = {"Zero", "One", "Two", "Three", "Four", "Five", "Six", "Seven", "Eight", "Nine"};
        if (Key.size() == 1 && Key[0] >= L'0' && Key[0] <= L'9') return Digits[Key[0] - L'0'];
        return Utils::WStringToString(Key);
    }

    // A bind's keys left to right as FKey names; none when unset.
    static std::vector<std::string> KeysOf(const std::wstring& Modifier, const std::wstring& Key) {
        if (Key.empty() || Key == L"None") return {};
        std::vector<std::string> Keys;
        if (!Modifier.empty() && Modifier != L"None") Keys.push_back(FKeyName(Modifier));
        Keys.push_back(FKeyName(Key));
        return Keys;
    }

    void UIManager::FillPreferences() {
        auto& Settings = SaveManager::Get().Settings;
        Built(S->Prefs.AddHeader("Global Keybinds"), "Header");
        const auto AddBind = [this](std::string_view Label, const std::wstring& Modifier, const std::wstring& Key, int Target) {
            return Built(S->Prefs.AddKeyBind(Label, KeysOf(Modifier, Key), [this, Target]() { StartKeyCapture(Target); }), "KeyBind");
        };
        S->MenuBindRow = AddBind("Main Menu Toggle", Settings.MenuModifier, Settings.MenuKey, 0);
        S->RerollBindRow = AddBind("Direct Reroll Pal", Settings.RerollModifier, Settings.RerollKey, 2);
        S->CaptureRow = Built(S->Prefs.AddLabel(""), "Label");

        Built(S->Prefs.AddHeader("Pal Camera"), "Header");
        Built(S->Prefs.AddSwitch("Focus camera backdrop", Settings.bCameraBackdrop, [this](bool bOn) {
            SaveManager::Get().Settings.bCameraBackdrop = bOn;
            SaveManager::Get().SaveGlobal();
            if (CaptureWidget) {
                StopCapture();
                StartCapture();
            }
        }), "Switch").SetTooltip("Off shows the pal's surroundings behind it.");
        const double Scale = std::clamp(Settings.CameraRenderScale, kMinRenderScale, kMaxRenderScale);
        Built(S->Prefs.AddSlider("Render scale", Scale, kMinRenderScale, kMaxRenderScale, [this](double Value) {
            SaveManager::Get().Settings.CameraRenderScale = Value;
            // A drag sends many values; the capture is rebuilt once it settles.
            RescaleAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        }), "Slider").SetTooltip("The pal's render size against the screen's; above 1 smooths its edges.");
    }

    void UIManager::StartKeyCapture(int Target) {
        if (InputManager::Get().IsCapturing()) return;
        S->CaptureRow.SetText("Press any key or button... (Esc cancels)");

        InputManager::Get().StartCapture(
            [this, Target](const std::wstring& Key, const std::wstring& Mod) {
                auto& Settings = SaveManager::Get().Settings;
                if (Target == 0) {
                    Settings.MenuKey = Key;
                    Settings.MenuModifier = Mod;
                } else if (Target == 2) {
                    Settings.RerollKey = Key;
                    Settings.RerollModifier = Mod;
                }
                Settings.CacheKeybinds();
                SaveManager::Get().SaveGlobal();
                CaptureEndedAt = std::chrono::steady_clock::now();

                (Target == 0 ? S->MenuBindRow : S->RerollBindRow).SetKeys(KeysOf(Mod, Key));
                S->CaptureRow.SetText("");
            },
            [this]() {
                CaptureEndedAt = std::chrono::steady_clock::now();
                S->CaptureRow.SetText("");
            }
        );
    }

    void UIManager::PreloadUI(RC::Unreal::UObject* PC) {
        CurrentPlayerController = PC;
        Utils::LoadAssetSafely(L"/Game/Pal/Effect/Common/LevelUp/NS_LevelUp_Pal");
    }

    void UIManager::AddActions(PalUI::Client::Page Into) {
        auto Reroll = [this]() { PalProcessor::Get().ProcessPal(TargetPal, true); bNeedsRefresh = true; };
        auto Reset = [this]() { if (TargetPal && Utils::IsObjectValid(TargetPal)) { PalProcessor::Get().ResetPal(TargetPal); bNeedsRefresh = true; } };
        Built(Into.AddButtons({{"Reroll Pal"}, {"Reset Pal", PalUI::ButtonTone::Warning}},
                [Reroll, Reset](std::size_t Index) { Index == 0 ? Reroll() : Reset(); }), "Buttons");
    }

    void UIManager::FillSettings() {
        S->PackRows.clear();
        S->PackConfigs.clear();
        if (!S->Settings.IsValid() || !TargetPal) return;

        PalPersistData* currentPersist = SaveManager::Get().GetPersistData(TargetInstanceID);

        // 2. Fetch Pal Statistics
        bool IsRare = false, IsWild = false;
        std::wstring GenderStr = L"None", SkinName = L"";
        int LevelNum = 1, RankNum = 0, FriendshipNum = 0;
        std::vector<std::wstring> Traits;

        UObject* ParamComp = nullptr;
        Utils::GetPropertyValue(TargetPal, STR("CharacterParameterComponent"), ParamComp);
        if (ParamComp) {
            UObject* IndivParam = nullptr;
            Utils::GetPropertyValue(ParamComp, STR("IndividualParameter"), IndivParam);
            if (IndivParam) {
                struct { bool RetVal; } RareParams{false};
                Utils::CallFunction(IndivParam, STR("IsRarePal"), &RareParams);
                IsRare = RareParams.RetVal;

                struct { uint8_t RetVal; } GenderParams{0};
                Utils::CallFunction(IndivParam, STR("GetGenderType"), &GenderParams);
                GenderStr = (GenderParams.RetVal == 1) ? L"Male" : ((GenderParams.RetVal == 2) ? L"Female" : L"None");

                struct { int32_t RetVal = -1; } LevelParams;
                Utils::CallFunction(IndivParam, STR("GetLevel"), &LevelParams);
                LevelNum = LevelParams.RetVal == -1 ? 1 : LevelParams.RetVal;

                struct { int32_t RetVal = -1; } RankParams;
                Utils::CallFunction(IndivParam, STR("GetRank"), &RankParams);
                RankNum = RankParams.RetVal == -1 ? 0 : RankParams.RetVal;

                struct { int32_t RetVal = -1; } FriendshipParams;
                Utils::CallFunction(IndivParam, STR("GetFriendshipRank"), &FriendshipParams);
                FriendshipNum = FriendshipParams.RetVal;
                if (FriendshipNum == -1) {
                    struct { int32_t RetVal = -1; } LegacyFriendshipParams;
                    Utils::CallFunction(IndivParam, STR("GetFriendshipPoint"), &LegacyFriendshipParams);
                    FriendshipNum = LegacyFriendshipParams.RetVal == -1 ? 0 : LegacyFriendshipParams.RetVal;
                }

                struct { FName RetVal; } SkinParams{FName()};
                Utils::CallFunction(IndivParam, STR("GetSkinName"), &SkinParams);
                SkinName = SkinParams.RetVal.ToString();
                if (SkinName == L"None") SkinName = L"";

                // Strip synthetic dynamic ID so the UI matchmaker evaluates against the real skin
                if (SwapIdentity::IsDynamicSkin(SkinName)) {
                    SkinName = (currentPersist && !currentPersist->OriginalSkinName.empty()) ? currentPersist->OriginalSkinName : L"";
                }

                struct { TArray<FName> RetVal; } TraitsParams;
                Utils::CallFunction(IndivParam, STR("GetPassiveSkillList"), &TraitsParams);
                for (int32_t i = 0; i < TraitsParams.RetVal.Num(); ++i) {
                    Traits.push_back(TraitsParams.RetVal[i].ToString());
                }
            }
        }

        UObject* PalUtil = PalCore::FindObject<UObject>(STR("/Script/Pal.Default__PalUtility"));
        if (PalUtil) {
            struct { UObject* Actor; bool RetVal; } WildParams{TargetPal, false};
            Utils::CallFunction(PalUtil, STR("IsWildNPC"), &WildParams);
            IsWild = WildParams.RetVal;
        }

        std::wstring CurrentSwapLabel = currentPersist ? currentPersist->SwapLabel : L"";
        auto evaluations = ConfigManager::Get().EvaluateAllSwaps(TargetCharID, IsRare, GenderStr, Traits, LevelNum, SkinName, RankNum, FriendshipNum, IsWild, CurrentSwapLabel);

        int bestScore = 999999;
        for (const auto& eval : evaluations) {
            if (eval.IsValid && eval.Score < bestScore) bestScore = eval.Score;
        }

        double totalTiedWeight = 0.0;
        for (const auto& eval : evaluations) {
            if (eval.IsValid && eval.Score == bestScore) {
                double w = ConfigManager::Get().GetConfigs()[eval.ConfigIndex].SpawnWeight;
                if (w > 0.0) totalTiedWeight += w;
            }
        }

        int persistConfigIndex = currentPersist ? ConfigManager::Get().FindConfigIndex(currentPersist->PackName, currentPersist->SkinName, currentPersist->SwapLabel, currentPersist->SkelMeshPath, TargetCharID) : -1;

        std::map<std::wstring, std::vector<SwapEvaluation>> rawPacks;
        for (const auto& eval : evaluations) {
            if (bHideInvalidSwaps && !eval.IsValid && eval.ConfigIndex != persistConfigIndex) {
                continue;
            }
            rawPacks[ConfigManager::Get().GetConfigs()[eval.ConfigIndex].PackName].push_back(eval);
        }

        // 3. Consolidated Dropdown Reconstruction (Single Pre-Parse Pass)
        std::vector<std::wstring> newDropdownOptions;
        std::vector<int> newDropdownConfigIndices;

        struct FParsedDropdownItem {
            int ConfigIndex;
            std::wstring CleanLabel;
            std::vector<std::wstring> Tokens;
        };

        for (auto& [packName, evals] : rawPacks) {
            newDropdownOptions.push_back(L"[ " + packName + L" ]");
            newDropdownConfigIndices.push_back(-1); 

            std::vector<FParsedDropdownItem> parsedItems;
            parsedItems.reserve(evals.size());

            // Single Pre-parsing Pass: Extracts label, strips prefixes, tokenizes once
            for (auto& eval : evals) {
                auto& cfg = ConfigManager::Get().GetConfigs()[eval.ConfigIndex];
                std::wstring label = StripFallbackHash(cfg.SwapLabel);
                if (label.empty()) label = cfg.SkinName;
                if (label.empty()) {
                    label = cfg.SkelMeshPath;
                    size_t slash = label.find_last_of(L'/');
                    if (slash != std::wstring::npos) label = label.substr(slash + 1);
                    size_t dot = label.find(L'.');
                    if (dot != std::wstring::npos) label = label.substr(0, dot);
                }

                FParsedDropdownItem item{ eval.ConfigIndex, label, {} };

                if (label.rfind(L"SK_", 0) == 0 || label.rfind(L"sk_", 0) == 0 || label.find(L'_') != std::wstring::npos) {
                    std::wstring clean = label;
                    if (clean.rfind(L"SK_", 0) == 0 || clean.rfind(L"sk_", 0) == 0) clean = clean.substr(3);

                    std::wstring lowerClean = clean;
                    std::transform(lowerClean.begin(), lowerClean.end(), lowerClean.begin(), ::towlower);
                    std::wstring lowerCharID = TargetCharID;
                    std::transform(lowerCharID.begin(), lowerCharID.end(), lowerCharID.begin(), ::towlower);

                    if (lowerClean.rfind(lowerCharID + L"_", 0) == 0 && clean.length() >= TargetCharID.length() + 1) {
                        clean = clean.substr(TargetCharID.length() + 1);
                    } else if (lowerClean.rfind(lowerCharID, 0) == 0 && clean.length() >= TargetCharID.length()) {
                        clean = clean.substr(TargetCharID.length());
                        if (!clean.empty() && clean[0] == L'_') clean = clean.substr(1);
                    }
                    if (clean.empty()) clean = L"(Vanilla Mesh)";

                    size_t start = 0, end = 0;
                    while ((end = clean.find(L'_', start)) != std::wstring::npos) {
                        if (end != start) item.Tokens.push_back(clean.substr(start, end - start));
                        start = end + 1;
                    }
                    if (start < clean.length()) item.Tokens.push_back(clean.substr(start));

                    item.CleanLabel = clean;
                }

                parsedItems.push_back(std::move(item));
            }

            // Assembly Pass: Generates clean display strings from cached tokens
            for (const auto& item : parsedItems) {
                std::wstring display = item.CleanLabel;

                if (!item.Tokens.empty()) {
                    std::replace(display.begin(), display.end(), L'_', L' ');

                    // CamelCase spacing
                    std::wstring splitDisplay = L"";
                    if (!display.empty()) {
                        splitDisplay.push_back(display[0]);
                        for (size_t i = 1; i < display.size(); ++i) {
                            if ((display[i - 1] >= L'a' && display[i - 1] <= L'z') && (display[i] >= L'A' && display[i] <= L'Z')) {
                                splitDisplay.push_back(L' ');
                            }
                            splitDisplay.push_back(display[i]);
                        }
                        display = splitDisplay;
                    }
                }

                newDropdownOptions.push_back(L"   " + display);
                newDropdownConfigIndices.push_back(item.ConfigIndex);
            }
        }

        if (newDropdownOptions.empty()) {
            newDropdownOptions.push_back(L"   (No Skins Available)");
            newDropdownConfigIndices.push_back(-1);
        }


        // A section between corner dots.
        const auto Framed = [this]() { return S->Settings.AddFrame(); };

        // 3. Swap picker: one choice row per pack.
        Built(S->Settings.AddHeader("Current Swap"), "Header");
        PalUI::Client::Page Swap = Framed();
        std::vector<std::string> Labels;
        std::vector<int> Configs;
        std::wstring PackName;
        const auto EndPack = [&]() {
            if (Labels.empty()) return;
            std::size_t Selected = PALUI_NO_INDEX;
            for (std::size_t i = 0; i < Configs.size(); ++i) {
                if (Configs[i] == persistConfigIndex) Selected = i;
            }
            const std::size_t Pack = S->PackRows.size();
            // Slot 0 stands for "not from this pack", as a dropdown always shows one option.
            std::vector<std::string> Options{"-"};
            Options.insert(Options.end(), Labels.begin(), Labels.end());
            S->PackRows.push_back(Built(Swap.AddDropdown(Utils::WStringToString(PackName), std::move(Options),
                Selected == PALUI_NO_INDEX ? 0 : Selected + 1, [this, Pack](std::size_t Index) {
                if (Index == 0 || Pack >= S->PackConfigs.size() || Index - 1 >= S->PackConfigs[Pack].size()) return;
                PalProcessor::Get().ForceSwap(TargetPal, S->PackConfigs[Pack][Index - 1]);
                bNeedsRefresh = true;
            }), "Dropdown"));
            if (Pack == 0) {
                Built(S->PackRows.back().AddIconCheck(kHideInvalidIcon, bHideInvalidSwaps, [this](bool bOn) {
                    bHideInvalidSwaps = bOn;
                    bNeedsRefresh = true;
                }), "IconCheck").SetTooltip("Hide Invalid Swaps");
            }
            S->PackConfigs.push_back(Configs);
            Labels.clear();
            Configs.clear();
        };
        for (std::size_t i = 0; i < newDropdownOptions.size(); ++i) {
            const std::wstring& Option = newDropdownOptions[i];
            if (newDropdownConfigIndices[i] == -1) {
                EndPack();
                if (Option.rfind(L"[ ", 0) == 0) {
                    PackName = Option.substr(2, Option.size() >= 4 ? Option.size() - 4 : 0);
                } else {
                    Built(Swap.AddLabel(Utils::WStringToString(Option.substr(Option.find_first_not_of(L' ')))), "Label");
                }
                continue;
            }
            Labels.push_back(Utils::WStringToString(Option.substr(Option.find_first_not_of(L' '))));
            Configs.push_back(newDropdownConfigIndices[i]);
        }
        EndPack();

        // 6. Dynamic Size Slider
        if (currentPersist && persistConfigIndex != -1) {
            auto& activeCfg = ConfigManager::Get().GetConfigs()[persistConfigIndex];
            if (activeCfg.MinSizeMultiplier < activeCfg.MaxSizeMultiplier) {
                double currentVal = currentPersist->SizeMultiplier > 0.0 ? currentPersist->SizeMultiplier : 1.0;
                currentVal = std::clamp(currentVal, activeCfg.MinSizeMultiplier, activeCfg.MaxSizeMultiplier);
                Built(S->Settings.AddSlider("Size Adjustment", currentVal, activeCfg.MinSizeMultiplier, activeCfg.MaxSizeMultiplier, [this](double NewValue) {
                    ApplySize(NewValue);
                    TriggerSaveDebounced(); // <--- Debounce disk write!
                }), "Slider");
            }
        }

        // 7. Shape Keys / Morph Sliders
        if (currentPersist && persistConfigIndex != -1) {
            auto& activeCfg = ConfigManager::Get().GetConfigs()[persistConfigIndex];
            if (!activeCfg.MorphTargetList.empty()) {
                Built(S->Settings.AddHeader("Morph Targets"), "Header");
                for (auto& morph : activeCfg.MorphTargetList) {
                    if (morph.type != L"Restrict" && morph.minVal < morph.maxVal) {
                        const double currentVal = currentPersist->MorphSet[morph.target];
                        Built(S->Settings.AddSlider(Utils::WStringToString(morph.target), currentVal, morph.minVal, morph.maxVal, [this, MorphName = morph.target](double NewValue) {
                            ApplyMorph(MorphName, NewValue);
                            TriggerSaveDebounced(); // <--- Debounce disk write!
                        }), "Slider");
                    }
                }
            }
        }

        // 8. Dynamic Log Output
        if (currentPersist && currentPersist->SizeMultiplier > 0.0 && std::abs(currentPersist->SizeMultiplier - 1.0) > 0.005) {
            wchar_t sizeBuf[32];
            swprintf(sizeBuf, 32, L"Size Modifier: %.2fx", currentPersist->SizeMultiplier);
            Built(S->Settings.AddLabel(Utils::WStringToString(sizeBuf)), "Label");
        }
        
        Built(S->Settings.AddHeader("Matchmaker Log"), "Header");
        PalUI::Client::Page Log = Framed();
        Log.FillHeight();

        if (evaluations.empty()) {
            Built(Log.AddLabel(Utils::WStringToString(L"No swaps configured for this Pal.")), "Label");
            return;
        }

        // Per pack, in the order packs first appear: winners by chance, then the outranked, then the rejected.
        struct FLogLine {
            std::wstring Label;
            double Chance = 0.0;
            bool bValid = false;
            bool bCurrent = false;
            std::wstring Reason;
        };
        std::vector<std::pair<std::wstring, std::vector<FLogLine>>> LogPacks;
        for (const auto& eval : evaluations) {
            if (bHideInvalidSwaps && !eval.IsValid) continue;
            auto& cfg = ConfigManager::Get().GetConfigs()[eval.ConfigIndex];

            std::wstring displayLabel = StripFallbackHash(cfg.SwapLabel);
            if (displayLabel.empty()) displayLabel = cfg.SkinName;
            if (displayLabel.empty() && !cfg.SkelMeshPath.empty()) {
                std::wstring meshName = cfg.SkelMeshPath;
                size_t slash = meshName.find_last_of(L'/');
                if (slash != std::wstring::npos) meshName = meshName.substr(slash + 1);
                size_t dot = meshName.find(L'.');
                if (dot != std::wstring::npos) meshName = meshName.substr(0, dot);
                if (meshName.rfind(L"SK_", 0) == 0 || meshName.rfind(L"sk_", 0) == 0) meshName = meshName.substr(3);
                displayLabel = meshName;
            }
            if (displayLabel.empty()) displayLabel = L"(Unlabeled)";
            std::replace(displayLabel.begin(), displayLabel.end(), L'_', L' ');

            double chance = 0.0;
            if (eval.IsValid && eval.Score == bestScore && totalTiedWeight > 0.0 && cfg.SpawnWeight > 0.0) {
                chance = cfg.SpawnWeight / totalTiedWeight;
            }

            auto Pack = std::find_if(LogPacks.begin(), LogPacks.end(), [&](const auto& Each) { return Each.first == cfg.PackName; });
            if (Pack == LogPacks.end()) {
                LogPacks.emplace_back(cfg.PackName, std::vector<FLogLine>{});
                Pack = std::prev(LogPacks.end());
            }
            Pack->second.push_back({displayLabel, chance, eval.IsValid, eval.ConfigIndex == persistConfigIndex, eval.RejectionReason});
        }

        for (auto& [Pack, Lines] : LogPacks) {
            std::stable_sort(Lines.begin(), Lines.end(), [](const FLogLine& A, const FLogLine& B) {
                if (A.bValid != B.bValid) return A.bValid;
                return A.Chance > B.Chance;
            });
            Built(Log.AddLabel(Utils::WStringToString(Pack)), "Label");
            for (const FLogLine& Line : Lines) {
                if (Line.bValid) {
                    wchar_t pctBuf[16];
                    swprintf(pctBuf, 16, L"%.0f%%", Line.Chance * 100.0);
                    const std::string Label = Utils::WStringToString(L"   " + Line.Label);
                    const PalUI::Client::Row Meter = Built(Log.AddMeter(Label, Line.Chance, Utils::WStringToString(pctBuf)), "Meter");
                    if (Line.bCurrent) Meter.SetSelected(true);
                    else Meter.SetDimmed(true);
                    continue;
                }
                // A rejected swap reads as an empty meter; its reason sits in the tooltip.
                const PalUI::Client::Row Rejected = Built(Log.AddMeter(Utils::WStringToString(L"   " + Line.Label), 0.0, "0%"), "Meter");
                if (Line.bCurrent) Rejected.SetSelected(true);
                else Rejected.SetWarning(true);
                if (!Line.Reason.empty()) Rejected.SetTooltip(Utils::WStringToString(Line.Reason));
            }
        }
    }

    void UIManager::Tick() {
        if (!S->Choices.empty() && (!S->Choice || !S->Choice->IsPending())) ShowNextChoice();
        if (!S->Window) return;

        if (bWasOpen && !S->Window->IsOpen()) {
            OnClosed();
            return;
        }
        if (S->bCloseRequested || !TargetPal || !Utils::IsObjectValid(TargetPal)) {
            Close();
            return;
        }

        if (RescaleAt && std::chrono::steady_clock::now() >= *RescaleAt) {
            RescaleAt.reset();
            SaveManager::Get().SaveGlobal();
            if (CaptureWidget) StopCapture();
            if (SaveManager::Get().Settings.bFocusPal) StartCapture();
        }
        if (CaptureWidget) {
            if (CapturedPal != TargetPal) {
                StopCapture();
                StartCapture();
            }
            PlaceCapture();
        }

        // 1. Tick the standalone InputManager if in capture mode
        if (InputManager::Get().IsCapturing()) {
            InputManager::Get().Tick(CurrentPlayerController);
            return;
        }

        // 2. Debounced save
        if (bPendingDiskSave) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - LastSliderChangeTime).count();
            if (elapsed >= 500) { 
                bPendingDiskSave = false;
                SaveManager::Get().SaveWorldData();
            }
        }

        // 3. Auto-detect background size updates on Pal
        PalPersistData* p = SaveManager::Get().GetPersistData(TargetInstanceID);
        if (p) {
            if (p->SizeMultiplier != LastObservedSize || p->SwapLabel != LastObservedLabel) {
                LastObservedSize = p->SizeMultiplier;
                LastObservedLabel = p->SwapLabel;
                bNeedsRefresh = true;
            }
        }

        if (bPrefsStale) {
            bPrefsStale = false;
            if (S->Prefs.IsValid() && S->Prefs.Clear()) FillPreferences();
        }

        if (bNeedsRefresh) {
            bNeedsRefresh = false;
            if (S->Settings.Clear()) {
                FillSettings();
                if (IsTargetLocked() != S->bShownLocked) {
                    S->bShownLocked = !S->bShownLocked;
                    S->Window->SetTitleIcon(S->bShownLocked ? kLockIcon : kUnlockedIcon);
                }
            } else if (S->Window->Reset()) {
                Fill();
            } else {
                DP_LOG(Warning, "PalUI could not clear the menu for a refresh; reopen it to see the change.");
            }
        }
    }
}
