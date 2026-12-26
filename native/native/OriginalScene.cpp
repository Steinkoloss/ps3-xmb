#include "OriginalScene.h"
#include "LocalClock.h"
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QMatrix4x4>
#include <QTime>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace {
QJsonArray identity() { return {1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1}; }
QJsonObject quadUniforms() { return {{"_MVM",identity()},{"_Colour1",QJsonArray{1,1,1,1}},{"_Colour2",QJsonArray{1,1,1,1}}}; }
QJsonObject graph(QJsonArray passes) { return {{"schema","moyou.render-graph.v1"},{"passes",passes}}; }
QJsonObject pass(const QString& name, const QString& fragment, QJsonObject uniforms, QJsonObject textures) {
    return {{"name",name},{"vertex","lines/lib/moyou/background.vpo"},
        {"fragment","lines/lib/moyou/" + fragment + ".fpo"},{"uniforms",uniforms},{"textures",textures}};
}
}

namespace {
double presetHour(const QString& preset, double hour) {
    if (!std::isfinite(hour) || hour > 24) throw std::runtime_error("Invalid original background time");
    if (hour < 0 && preset == "clock") {
        return LocalClock::hour();
    }
    if (hour < 0) hour = preset == "day" ? 12 : preset == "yoake" ? 6 : preset == "higure" ? 18 : 0;
    return hour;
}
// The sheet's texture coordinates: v, and a fade over the outer tenth of each edge.
std::vector<float> sheetCoordinates() {
    std::vector<float> values;
    for (unsigned y = 0; y < 128; ++y) for (unsigned x = 0; x < 128; ++x) {
        const auto u = float(x) / 127.0f, v = float(y) / 127.0f;
        values.push_back(v);
        values.push_back(std::min(1.0f,(0.5f-std::abs(0.5f-u))*10.0f) * std::min(1.0f,(0.5f-std::abs(0.5f-v))*10.0f));
    }
    return values;
}
void checkMonth(double month) {
    if (!(month >= 1 && month < 13)) throw std::runtime_error("Invalid original background month");
}
}

OriginalDisplay::OriginalDisplay(const QString& shaders, const QString& reference, const QString& preset,
                                 OriginalSimulation::Constants constants, double month, double hour) :
    shaders_(shaders), reference_(reference), preset_(preset), constants_(std::move(constants)) {
    checkMonth(month);
    month_ = month;
    hour_ = presetHour(preset,hour);
    line_ = originalMenu(reference,preset,"LINE1",hour_);
    background_ = originalMenu(reference,preset,"BACKGROUND",hour_);
    hdr_ = originalMenu(reference,preset,"HDR",hour_);
    build();
}

// 0x02052ad8: day curve, night time and month blend uniforms of the background.
QJsonObject OriginalDisplay::backgroundTime() const {
    const auto day = float(hour_/24), spread = background_.at("DAYSPREAD");
    const auto month = float(month_ - 1);
    const auto smooth = [](float a, float b, float x) { x = std::clamp((x-a)/(b-a),0.0f,1.0f); return x*x*(3-2*x); };
    return {{"_DayTime",QJsonArray{((2*day*day*day-3*day*day+day)*spread-2*day*day*day+3*day*day)*2400}},
        {"_MonthTime",QJsonArray{(month - std::floor(month)) * 30}},
        {"_NightTime",QJsonArray{(day < 0.5f ? day+0.5f : day-0.5f)*2400}},
        {"_NightDayBlend",QJsonArray{1+background_.at("NIGHTBLEND")*(smooth(4.0f/24,6.0f/24,day)*(1-smooth(18.0f/24,20.0f/24,day))-1)}}};
}

void OriginalDisplay::setTime(double month, double hour) {
    checkMonth(month);
    hour_ = presetHour(preset_,hour);
    const bool textures = int(month) != int(month_);   // the month picks the colour textures
    month_ = month;
    if (textures) { build(); return; }
    const auto time = backgroundTime();
    for (auto i = time.begin(); i != time.end(); ++i) display_->uniform("background",i.key(),i.value().toArray());
}

void OriginalDisplay::build() {
    const auto& shaders = shaders_;
    const auto& line = line_;
    const auto& background = background_;
    const auto month = unsigned(month_);
    const auto& weights = constants_.glare;
    auto bgUniforms = quadUniforms();
    const auto time = backgroundTime();
    for (auto i = time.begin(); i != time.end(); ++i) bgUniforms[i.key()] = i.value();
    bgUniforms["_NightBrightness"] = QJsonArray{background.at("NIGHTWHITBIAS")};
    bgUniforms["_Alpha"] = QJsonArray{1};
    const auto monthPath = [&](const QString& type, unsigned index) {
        return QJsonObject{{"file",QString("lines/textures/month_bg/%1/%2.dds").arg(type).arg(index,2,10,QChar('0'))}};
    };
    auto bg = pass("background","back_colours0",bgUniforms,{
        {"0",monthPath("rgb",month)},{"1",monthPath("rgb",month%12+1)},
        {"2",monthPath("night",month)},{"3",monthPath("night",month%12+1)}});
    // 64x32, with texture v running up the screen like the composition's quad.
    // Static between time/menu/crop changes, so cached in its target across frames.
    bg["width"] = 64; bg["height"] = 32; bg["format"] = "rgba16f"; bg["bottomUp"] = true; bg["cached"] = true;
    // Folds of the sheet add up (ONE/ONE); the encode table splits the value over red and green.
    // The composition reads nothing but those two.
    QJsonObject sheet = {{"name","ribbon"},{"geometry","sheet"},{"blend","add"},{"format","rg8"},{"banded","slice"},
        {"vertex",QString("lines/lib/moyou/lines%1.vpo").arg(int(line.at("SHADER")))},
        {"fragment",QString("lines/lib/moyou/lines%1.fpo").arg(int(line.at("SHADER")))},
        {"uniforms",QJsonObject{{"_Spacing",QJsonArray{line.at("SPACING")}},{"_Thinness",QJsonArray{line.at("THINNESS")}},
            {"_Fresnel",QJsonArray{line.at("FRESNEL")}},{"_Brightness",QJsonArray{line.at("BRIGHTNESS")}},
            {"_MipmapBias",QJsonArray{line.at("MIPMAPBIAS")}}}},
        {"textures",QJsonObject{{"0",QJsonObject{{"native","stripes"}}},
            {"1",QJsonObject{{"file","lines/textures/TGA/freslut1.tga"},{"wrapS","repeat"}}},{"2",QJsonObject{{"native","encode"}}}}}};
    auto colours = quadUniforms();
    colours["_ScreenOffset"] = QJsonArray{0.25,0.25};   // the ribbon is sampled between pixels
    colours["_ScreenSizeRecip"] = QJsonArray{1.0/1920,1.0/1080};
    auto composite = pass("composition","LinesController",colours,{
        {"0",QJsonObject{{"pass","ribbon"}}},{"1",QJsonObject{{"pass","background"}}},
        {"15",QJsonObject{{"native","exposure0"}}},{"14",QJsonObject{{"native","exposure1"}}},
        {"13",QJsonObject{{"native","noise"},{"repeat",true}}}});
    composite["vertex"] = "lines/lib/moyou/LinesController.vpo";
    // The gradient, the vertical colour ramp and window positions (ribbon and noise lookups)
    // all count up from the bottom of the screen.
    composite["bottomUp"] = true;
    composite["windowBottomUp"] = true;
    composite["banded"] = "slice"; composite["output"] = true;
    QJsonArray passes{bg,sheet,composite};
    auto glareSource = pass("glare-source-pre","GlareSourcePre",quadUniforms(),{{"0",QJsonObject{{"pass","composition"}}}});
    glareSource["fragment"] = "lines/lib/glutils/GlareSourcePre.fpo";
    auto sourceUniforms = glareSource["uniforms"].toObject();
    sourceUniforms["_Exposure"] = QJsonArray{hdr_.at("EXPOSURE")};
    sourceUniforms["_WhiteSqrRcp"] = QJsonArray{1.0/(hdr_.at("WHITELEVEL")*hdr_.at("WHITELEVEL"))};
    glareSource["uniforms"] = sourceUniforms;
    // Two steps, mostly one axis each, averaging every source pixel.
    glareSource["areaSampled"] = true;
    glareSource["width"] = 128; glareSource["heightDivisor"] = 2; glareSource["format"] = "rgba16f"; glareSource["banded"] = "slice";
    passes.append(glareSource);
    auto source = pass("glare-source","GlareSource",quadUniforms(),{{"0",QJsonObject{{"pass","glare-source-pre"}}}});
    source["fragment"] = "lines/lib/glutils/GlareSource.fpo";
    source["areaSampled"] = true;
    source["width"] = 128; source["height"] = 64; source["format"] = "rgba16f"; source["mipmaps"] = true; source["banded"] = "rows";
    passes.append(source);
    // Run all six horizontal blurs before all six vertical blurs: the six levels are
    // independent on each axis, so this removes five GPU read-after-write cache flushes.
    for (unsigned axis = 0; axis < 2; ++axis) {
        for (unsigned level = 0; level < 6; ++level) {
            const auto horizontal = QString("glare-x-%1").arg(level), vertical = QString("glare-y-%1").arg(level);
            QJsonObject uniforms{{"_ModelviewProjection",identity()},
                {"_Offset",QJsonArray{axis == 0 ? double(1u << level)/128 : 0,axis == 1 ? double(1u << level)/64 : 0}}};
            for (unsigned tap = 0; tap < 8; ++tap) {
                const auto& w = weights.taps[tap];
                uniforms[QString("_Weights%1").arg(tap)] = QJsonArray{w[0],w[1],w[2],0};
            }
            QJsonObject texture{{"pass",axis == 0 ? QString("glare-source") : horizontal}};
            if (axis == 0) texture["level"] = int(level);
            QJsonObject blur{{"name",axis == 0 ? horizontal : vertical},
                {"vertex","lines/lib/glutils/Gaussian.vpo"},{"fragment","lines/lib/glutils/Gaussian.fpo"},
                {"uniforms",uniforms},{"textures",QJsonObject{{"0",texture}}},
                {"width",int(128u >> level)},{"height",int(64u >> level)},{"format","rgba16f"}};
            // Each direction's six sizes are the mipmap levels of one texture.
            if (level) { blur["levelOf"] = axis == 0 ? "glare-x-0" : "glare-y-0"; blur["level"] = int(level); }
            passes.append(blur);
        }
    }
    QString previous;
    for (int level = 5; level >= 0; --level) {
        const auto name = QString("glare-sum-%1").arg(level);
        auto sum = pass(name,"ApplyDisplay",quadUniforms(),{{"0",QJsonObject{{"pass",QString("glare-y-%1").arg(level)}}}});
        sum["fragment"] = "lines/lib/glutils/ApplyDisplay.fpo";
        auto uniforms = sum["uniforms"].toObject(); uniforms["_GlareWeight"] = QJsonArray{weights.levels[level]};
        sum["uniforms"] = uniforms; sum["width"] = 128; sum["height"] = 64; sum["format"] = "rgba16f"; sum["blend"] = "add";
        if (!previous.isEmpty()) sum["into"] = previous;
        passes.append(sum); previous = name;
    }
    auto final = pass("display","ToneApplyDisplay",quadUniforms(),{
        {"1",QJsonObject{{"pass",previous}}},{"13",QJsonObject{{"native","noise"},{"repeat",true}}}});
    final["fragment"] = "lines/lib/glutils/ToneApplyDisplay.fpo";
    auto finalUniforms = final["uniforms"].toObject(); finalUniforms["_GlareWeight"] = QJsonArray{1};
    // Glare and particles blend straight into the 8-bit framebuffer, as the console's do: a
    // dither value above the glare clamps to 0 instead of darkening the picture.
    final["windowBottomUp"] = true;
    // The glare source was the last to read the picture's alpha; from here on it is opaque.
    final["opaque"] = true;
    final["uniforms"] = finalUniforms; final["into"] = "composition"; final["blend"] = "add";
    passes.append(final);
    // The particle layer draws after the lines layer's glare and tone stage: it has its own
    // glare program (particles_second), and drawn earlier its glints would bloom twice.
    for (const auto* program : {"particles_quads","particles_second"})
        passes.append(QJsonObject{{"name",QString(program)},{"geometry","particles"},
            {"vertex",QString("lines/lib/particles/%1.vpo").arg(program)},
            {"fragment",QString("lines/lib/particles/%1.fpo").arg(program)},
            {"into","composition"},{"blend","add"},{"uniforms",QJsonObject{}},
            {"particleBit",QString(program) == "particles_quads" ? 1 : 2},
            // 0x02060660: alpha test GREATER 0, additive ONE/ONE; 0x0205c254: no depth/cull/stencil.
            {"alphaTest","greater0"},
            {"textures",QJsonObject{{"0",QJsonObject{{"file","lines/particles/proc_iridescent.tga"},
                {"wrapS","mirror"},{"wrapT","mirror"}}}}}});
    display_ = std::make_unique<Renderer>(shaders,graph(passes),reference_);
    display_->particleScale(sparkles_);
    for (int i = 0; i < 4; ++i) {
        colours_[i] = display_->parameter("composition",QString("_Colour%1").arg(i + 1));
        const auto prefix = QString::number(i + 1);
        gradient_[i][0] = background_.at(prefix + "RED");
        gradient_[i][1] = background_.at(prefix + "GREEN");
        gradient_[i][2] = background_.at(prefix + "BLUE");
    }
    texel_ = display_->parameter("composition","_ScreenSizeRecip");
    using PU = RopeSolver::ParticleUniforms;
    for (int second = 0; second < 2; ++second) {
        const QString program = second ? "particles_second" : "particles_quads";
        auto& p = particles_[second];
        p.projection = display_->parameter(program,"_ModelviewProjection");
        p.view = display_->parameter(program,"_Modelview");
        p.lightPack = display_->parameter(program,"_LightPack");
        for (int row = 0; row < 4; ++row) p.lightRows[row] = display_->parameter(program,QString("_LightPack[%1]").arg(row));
        p.vectors.clear();
        // Same-named parameters can exist in both stages with different values.
        for (const auto& [name, idx, count] : std::initializer_list<std::tuple<const char*, int, int>>{
                {"_ParticleSize",PU::ParticleSize,3},{"_Transparency",PU::Transparency,2},{"_Focus",PU::Focus,4},
                {"_FocusCurves",PU::FocusCurves,3},{"_FrontFacingQuaternion",PU::FrontFacingQuaternion,4},
                {"_LifeBoundsMin",PU::LifeBoundsMin,3},{"_LifeBoundsMax",PU::LifeBoundsMax,3},
                {"_Darkness",PU::Darkness,2},{second ? "_Glare" : "_NearControl",second ? PU::Glare : PU::NearControl,4}})
            p.vectors.push_back({display_->parameter(program,name,1),idx,count,false});
        for (const auto& [name, idx, count] : std::initializer_list<std::tuple<const char*, int, int>>{
                {second ? "_Glare" : "_NearControl",second ? PU::FragGlare : PU::FragNearControl,4},
                {"_Color",PU::Color,3},{"_IridescentExp",PU::IridescentExp,1},{"_Gamma",PU::Gamma,1}})
            p.vectors.push_back({display_->parameter(program,name,2),idx,count,true});
    }
    exposure_.reset();
    backgroundCrop_ = QRectF();
    display_->meshCoordinates(sheetCoordinates());
    const auto& textures = constants_.textures;
    display_->texture("stripes",QSize(textures[0].width,textures[0].height),textures[0].rgba.data());
    display_->texture("encode",QSize(textures[1].width,textures[1].height),textures[1].rgba.data());
}

// Preset "clock": the simulation re-blended its menus; take the same blend for the
// display uniforms (every blended value is a uniform, so no rebuild).
void OriginalDisplay::applyMenus(const OriginalSimulation::Frame& frame) {
    menus_ = frame.menus;
    if (preset_ != "clock" || frame.menuHour < 0) return;
    line_ = originalMenu(reference_,preset_,"LINE1",frame.menuHour);
    background_ = originalMenu(reference_,preset_,"BACKGROUND",frame.menuHour);
    for (int i = 0; i < 4; ++i) {
        const auto prefix = QString::number(i + 1);
        gradient_[i][0] = background_.at(prefix + "RED");
        gradient_[i][1] = background_.at(prefix + "GREEN");
        gradient_[i][2] = background_.at(prefix + "BLUE");
    }
    hdr_ = originalMenu(reference_,preset_,"HDR",frame.menuHour);
    constants_.glare = frame.glare;
    display_->uniform("background","_NightBrightness",QJsonArray{background_.at("NIGHTWHITBIAS")});
    for (const auto& [uniform, key] : std::initializer_list<std::pair<const char*, const char*>>{{"_Spacing","SPACING"},
            {"_Thinness","THINNESS"},{"_Fresnel","FRESNEL"},{"_Brightness","BRIGHTNESS"},{"_MipmapBias","MIPMAPBIAS"}})
        display_->uniform("ribbon",uniform,QJsonArray{line_.at(key)});
    display_->uniform("glare-source-pre","_Exposure",QJsonArray{hdr_.at("EXPOSURE")});
    display_->uniform("glare-source-pre","_WhiteSqrRcp",QJsonArray{1.0/(hdr_.at("WHITELEVEL")*hdr_.at("WHITELEVEL"))});
    for (unsigned level = 0; level < 6; ++level) {
        for (const auto& pass : {QString("glare-x-%1").arg(level),QString("glare-y-%1").arg(level)})
            for (unsigned tap = 0; tap < 8; ++tap) {
                const auto& w = frame.glare.taps[tap];
                display_->uniform(pass,QString("_Weights%1").arg(tap),QJsonArray{w[0],w[1],w[2],0});
            }
        display_->uniform(QString("glare-sum-%1").arg(level),"_GlareWeight",QJsonArray{frame.glare.levels[level]});
    }
}

void OriginalDisplay::show(const OriginalSimulation::Frame& frame, QSize size) {
    if (frame.menus != menus_) applyMenus(frame);
    // A screen showing part of a wider canvas: geometry rasterizes through an offset viewport,
    // the background gradient samples the same sub-rectangle.
    const auto& k = corners_;
    const auto near = [](double a, double b) { return std::abs(a - b) < 1e-9; };
    const bool upright = near(k[0].y(),k[1].y()) && near(k[0].x(),k[3].x()) && k[1].x() > k[0].x() && k[3].y() > k[0].y();
    QRectF viewport;
    if (upright) {
        viewport = QRectF(k[0],k[2]);
        display_->mapping({},{});
    } else {
        double left = 1e300, top = 1e300, right = -1e300, bottom = -1e300;
        for (const auto& corner : k) {
            left = std::min(left,corner.x()); right = std::max(right,corner.x());
            top = std::min(top,corner.y()); bottom = std::max(bottom,corner.y());
        }
        viewport = QRectF(left,top,right - left,bottom - top);
        // Keep the screen's pixel density: its top edge, in canvas units, spans size.width().
        const double edge = std::hypot((k[1].x() - k[0].x()) * aspect_,k[1].y() - k[0].y());
        const double perUnit = size.width() / edge;
        const QSize source(std::max(1,int(std::lround(viewport.width() * aspect_ * perUnit))),
                           std::max(1,int(std::lround(viewport.height() * perUnit))));
        std::array<QPointF,4> mapped;
        for (unsigned i = 0; i < 4; ++i)
            mapped[i] = QPointF((k[i].x() - left) / viewport.width(),(k[i].y() - top) / viewport.height());
        display_->mapping(source,mapped);
        size = source;
    }
    const bool cropped = viewport != QRectF(0,0,1,1);
    display_->geometryViewport(viewport);
    const QRectF bgCrop = cropped ? viewport : QRectF();
    if (bgCrop != backgroundCrop_) {
        display_->quadRect(QStringLiteral("background"), bgCrop);
        backgroundCrop_ = bgCrop;
    }
    // Colour 1 to 2 runs up the canvas, 3 to 4 across it; this target shows part of both ramps.
    const std::array<float,4> ends{float(1 - viewport.bottom()),float(1 - viewport.top()),float(viewport.left()),float(viewport.right())};
    for (int i = 0; i < 4; ++i) {
        const int from = i / 2 * 2, to = from + 1;
        float colour[4] = {0,0,0,1};
        for (int c = 0; c < 3; ++c)
            colour[c] = gradient_[from][c] + ends[i] * (gradient_[to][c] - gradient_[from][c]);
        display_->set(colours_[i],colour,4);
    }
    const float texel[2] = {1.0f / size.width(),1.0f / size.height()};
    display_->set(texel_,texel,2);
    display_->mesh(frame.sheet->front().data());
    if (exposure_ != frame.exposure) {   // changes with the HDR menu only
        for (unsigned i = 0; i < 2; ++i) display_->texture(QString("exposure%1").arg(i),QSize(128,128),(*frame.exposure)[i].data(),true,true);
        exposure_ = frame.exposure;
    }
    display_->texture(QStringLiteral("noise"),QSize(32,32),frame.noise.rgba.data(),false,true);
    display_->particles(frame.particles);
    if (frame.particles.empty()) return;
    const auto& u = frame.particleUniforms;
    display_->particleMask(u.passes);
    // RSX matrix parameters are rows; vectormath memory is column-major.
    const auto rows = [](const RopeSolver::Matrix& columns) {
        RopeSolver::Matrix out; for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) out[r * 4 + c] = columns[c * 4 + r]; return out; };
    const auto projection = rows(frame.projection), view = rows(frame.view), pack = rows(u.lightPack), light = rows(u.fragmentLightPack);
    for (const auto& p : particles_) {
        display_->set(p.projection,projection.data(),16);
        display_->set(p.view,view.data(),16);
        display_->set(p.lightPack,pack.data(),16);
        for (int row = 0; row < 4; ++row) display_->set(p.lightRows[row],light.data() + row * 4,4);
        for (const auto& vector : p.vectors)
            display_->set(vector.parameter,(vector.fragment ? u.fragment[vector.index] : u.vertex[vector.index]).data(),vector.count);
    }
}

QImage OriginalDisplay::capture(QSize size) { return display_->capture(size).convertToFormat(QImage::Format_RGB32); }

OriginalScene::OriginalScene(const QString& shaders, const QString& reference, const QString& cpu,
                             const QString& spline, const QString& preset, double month, double hour) :
    simulation_(shaders,reference,cpu,spline,preset,presetHour(preset,hour)),
    display_(shaders,reference,preset,simulation_.constants(),month,hour) {}

// Interleaved as the captures and checkpoints store it: position, normal, coordinates.
std::vector<float> OriginalScene::mesh() const {
    const auto coordinates = sheetCoordinates();
    std::vector<float> values;
    for (size_t i = 0; i < frame_.sheet->size(); ++i) {
        values.insert(values.end(),(*frame_.sheet)[i].begin(),(*frame_.sheet)[i].begin() + 7);
        values.insert(values.end(),coordinates.begin() + i * 2,coordinates.begin() + i * 2 + 2);
    }
    return values;
}

void OriginalScene::replay(const std::vector<float>& mesh, std::vector<float> particles, std::vector<uint8_t> noise) {
    if (mesh.size() != 128 * 128 * 9) throw std::runtime_error("Wrong-sized captured sheet");
    auto sheet = std::make_shared<SurfaceEvaluator::Mesh>(128 * 128);
    for (size_t i = 0; i < sheet->size(); ++i) std::copy_n(mesh.begin() + i * 9,7,(*sheet)[i].begin());
    replayMesh_ = std::move(sheet); replayParticles_ = std::move(particles); replayNoise_ = std::move(noise);
}

void OriginalScene::simulate(double seconds, QSize canvas) {
    frame_ = simulation_.step(seconds,canvas);
    if (replayMesh_) { frame_.sheet = replayMesh_; frame_.noise.rgba = replayNoise_; }
    if (!replayParticles_.empty() && !frame_.particles.empty()) frame_.particles = replayParticles_;
}

void OriginalScene::advance(double seconds, QSize size) {
    advance(seconds,size,QRect(QPoint(),size));
}

void OriginalScene::advance(double seconds, QSize canvas, QRect viewport) {
    simulate(seconds,canvas);
    display_.setViewport(QRectF(double(viewport.x()) / canvas.width(),double(viewport.y()) / canvas.height(),
        double(viewport.width()) / canvas.width(),double(viewport.height()) / canvas.height()));
    display_.show(frame_,viewport.size());
}

void OriginalScene::advance(double seconds, QSize canvas, const std::array<QPointF,4>& corners, QSize screen) {
    simulate(seconds,canvas);
    display_.setScreen(corners,double(canvas.width()) / canvas.height());
    display_.show(frame_,screen);
}
