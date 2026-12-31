// Called synchronously under the NR lock. Only a numbered, same-batch
// HUD-less display image with an unambiguous SL field can use this route.
const char* CheckLens(const LateTag& t, const Frame& f, D3D12_RESOURCE_DESC& d)
{
    if (!t.numbered || !t.field || t.field == t.color || t.x || t.y)
        return "lens field not paired or has unsupported metadata";
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (t.fieldState != read && t.fieldState != (read | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
        return "lens field is not shader-readable";
    if (f.inputs.depth == NrDepth::None || f.inputs.motion != NrMotion::Scaled || f.inputs.jittered ||
        DepthView(f.depthDesc.Format, g_nr.typedDepth) == DXGI_FORMAT_UNKNOWN ||
        MotionView(f.motionDesc.Format) == DXGI_FORMAT_UNKNOWN)
        return "lens alignment requires readable depth and scaled, unjittered motion";
    for (float step : { f.inputs.StepX(f.mvScaleX), f.inputs.StepY(f.mvScaleY) })
        if (!std::isfinite(step) || std::abs(step) < 1e-10f || std::abs(step) > 100.0f)
            return "lens motion scale out of range";
    ID3D12Device* device{};
    if (FAILED(t.field->GetDevice(IID_PPV_ARGS(&device))) || !device) return "no lens device";
    const bool same = device == g_nr.device;
    device->Release();
    if (!same) return "different lens device";
    d = t.field->GetDesc();
    if (!NrNgx::SingleImage(d) || d.MipLevels != 1 ||
        d.Flags & (D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        (d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && d.Format != DXGI_FORMAT_R32G32B32A32_FLOAT))
        return "unsupported lens layout or format";
    if (((t.fieldWidth || t.fieldHeight) && (d.Width != t.fieldWidth || d.Height != t.fieldHeight)) ||
        !((d.Width == f.width && d.Height == f.height) || (2 * d.Width == f.width && 2 * d.Height == f.height)))
        return "lens field must cover a full or half-size viewport";
    return nullptr;
}

void LensAccess(ID3D12GraphicsCommandList* list, bool reading)
{
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    for (auto* image : {late.alignedDepth.resource, late.alignedMotion.resource})
        LateBarrier(list, image, reading ? uav : read, reading ? read : uav);
}

// The driver has a field key, but the measured models produced identical RGB
// with and without a shear. Align our copies, never supply both transformations.
bool AlignGuides(ID3D12GraphicsCommandList* list, const LateTag& t, const D3D12_RESOURCE_DESC& d, Frame& f)
{
    const auto w = unsigned(d.Width), h = d.Height;
    const bool history = late.previous && late.wasWarped && !f.reset && late.previousField.resource &&
        late.previousField.format == d.Format && late.previousField.width == w && late.previousField.height == h;
    const bool mask = MaterialCurrent(f);
    if ((!g_nr.warpPipeline && !MakePipelineState(nr_warp_cso, sizeof nr_warp_cso, &g_nr.warpPipeline, "lens guides")) ||
        !LateImage(late.previousField, d.Format, w, h, false) ||
        !LateImage(late.alignedDepth, DXGI_FORMAT_R32_FLOAT, f.guideWidth, f.guideHeight, true) ||
        !LateImage(late.alignedMotion, DXGI_FORMAT_R32G32_FLOAT, f.motionWidth, f.motionHeight, true) ||
        (mask && !LateImage(late.alignedMask, g_nr.mask.format, f.guideWidth, f.guideHeight, true)))
        return false;
    if (!history) NoteReset(kResetEncode);
    const unsigned table = unsigned(g_nr.frame % kRing) * kDescriptorsPerFrame + (kTablesPerFrame - 1) * kTable;
    const View z{f.depth, DepthView(f.depthDesc.Format, g_nr.typedDepth)};
    const View mv{f.motion, MotionView(f.motionDesc.Format)};
    const View current{t.field, d.Format, true};
    const View prior = history ? View{late.previousField.resource, d.Format} : current;
    const View material = mask ? View{g_nr.mask.resource, g_nr.mask.format} : View{};
    WriteTable(table, {z, mv, current, prior, material, {}, {}},
               {late.alignedDepth.resource, late.alignedDepth.format}, nullptr);
    WriteTextureUav(table + kUav1, mask ? late.alignedMask.resource : nullptr, late.alignedMask.format);
    WriteTextureUav(table + kUav2, late.alignedMotion.resource, late.alignedMotion.format);

    NrConstants c{};
    c.width = w; c.height = h;
    c.guideWidth = f.guideWidth; c.guideHeight = f.guideHeight;
    c.outWidth = f.motionWidth; c.outHeight = f.motionHeight;
    c.depthBaseX = f.depthBaseX; c.depthBaseY = f.depthBaseY;
    c.motionBaseX = f.motionBaseX; c.motionBaseY = f.motionBaseY;
    c.stepX = f.inputs.StepX(f.mvScaleX); c.stepY = f.inputs.StepY(f.mvScaleY);
    c.flags = unsigned(mask);
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (mask) LateBarrier(list, g_nr.mask.resource, uav, read);
    g_bound = {};
    Dispatch(list, g_nr.warpPipeline, table, c, Groups(std::max(f.guideWidth, f.motionWidth), 8),
             Groups(std::max(f.guideHeight, f.motionHeight), 8));
    if (mask) LateBarrier(list, g_nr.mask.resource, read, uav);
    LensAccess(list, true);

    // Copy while the SL resource is valid. The next frame never reads a game pointer.
    const auto state = D3D12_RESOURCE_STATES(t.fieldState);
    LateBarrier(list, late.previousField.resource, read, D3D12_RESOURCE_STATE_COPY_DEST);
    LateBarrier(list, t.field, state, read);
    Clone(list, t.field, late.previousField);
    LateBarrier(list, t.field, read, state);
    f.depth = late.alignedDepth.resource;
    f.motion = late.alignedMotion.resource;
    f.depthDesc = f.depth->GetDesc(); f.motionDesc = f.motion->GetDesc();
    f.depthBaseX = f.depthBaseY = f.motionBaseX = f.motionBaseY = 0;
    f.lensAligned = true;
    if (++late.warped == 1 || late.warped % 600 == 0)
        Log("Lens guides: recorded=%u field=%ux%u depth=%ux%u motion=%ux%u material=%u history=%u",
            late.warped, w, h, f.guideWidth, f.guideHeight, f.motionWidth, f.motionHeight, unsigned(mask), unsigned(history));
    return true;
}
