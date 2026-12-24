#pragma once
#include <array>
#include <atomic>
#include <cmath>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <vector>
#include "CpuSolver.hpp"
#include "Eikonal.hpp"
#include "Geology.hpp"
#include "GpuSolver.hpp"
#include "Material.hpp"
#include "ModelImport.hpp"
#include "Params.hpp"
#include "Segy.hpp"
#include "Wavelet.hpp"

// t0: firing step. x: source position (m) at the firing instant. The whole source time
// function is injected there: at low frequency it lasts seconds, and following the towed
// source from cell to cell put a step into it at every cell crossing (grid-scale noise).
struct Shot { bool main; double t0; double x; };

// Auto: the engine that is faster on this computer for the current grid (measured, see chooseEngine)
enum class Engine { Auto, Gpu, Cpu };
// What the engine badge shows. Cpu: the GPU cannot be used (reason says why)
enum class BadgeKind { Init, Gpu, ForcedCpu, Warning, Cpu, AutoCpu };
struct Badge {
    BadgeKind kind = BadgeKind::Init;
    std::string label;     // text after the icon
    std::string reason;    // second line under the badge
};

struct NumericalStatus {
    double dt_max, cfl_ratio;
    double fTop;         // highest frequency of the source (Hz): 5 % of the spectrum's peak
    double ppw;          // grid points per wavelength at fTop in the slowest medium
    double distortion;   // waveform error after 1000 m in the slowest medium (waveDistortion, 0..1)
    // Grid spacing (m, steps of 0.5) and time coefficient (steps of 0.05) that keep the distortion
    // within 5 % with the least computing; 0: finer than 0.5 m needed
    double dhSuggest, dtSuggest;
    int level() const { return distortion <= 0.05 ? 0 : distortion <= 0.25 ? 1 : 2; }   // good / fair / poor
};

// Simulation controller: the global state and event handlers of the HTML page
// (startMode/stopMode/loop/cpuLoop/gpuLoop/fireShot/update* handlers) minus the drawing.
// Everything runs on the GUI thread except the CPU solver threads and the eikonal task.
class Simulation {
public:
    Simulation();
    ~Simulation();

    // Requires a current GL context (for the wave texture and the GPU engine).
    void init(bool glAvailable);
    // Called once per frame. now = seconds since start, frameDt = real seconds since last call.
    void update(double now, double frameDt);

    // ── Toolbar actions ──
    void startMode(Mode m);
    void stopMode();
    void togglePause();
    void setEngine(Engine e);   // a running simulation starts again; Auto measures afresh
    void toggleSismoOnly() { p.sismo_only = !p.sismo_only; }
    void toggleExpandingBox() { p.expanding_box = !p.expanding_box; }
    void toggleFreeSurface();
    void toggleObs();

    // ── Setting handlers (call after changing the matching field in p) ──
    void onFdOrder();
    void onGridSize(double now);        // debounced 100 ms like setGridSize()
    void onTimeStep();
    void onNpml();
    void onCableLen();
    void onReceiverSpacing(bool forceReset = true);
    void onShipX(double x);
    void onSourceOffset();
    void onGeology();
    void onDomainWidth(double now);
    void onDomainHeight(double now);
    void onObsSpacing();

    // ── Imported subsurface model ──
    // vel (m/s) is required; rho (g/cm^3) may be empty: the density then follows the
    // velocity (Gardner). z = 0 of the model is the sea surface; the domain takes the
    // model's size. Fails (and changes nothing) on an unusable model.
    bool loadModel(GridModel vel, GridModel rho, std::string& err);
    void clearModel();   // back to the built-in flat-layer model
    // Velocity (m/s) at each grid node from the first row at or below the sea surface (j0) down,
    // nz rows of W_sim: the model's own values, not the cell average the solver uses, so that
    // its layers stay distinct (the drawing window opens the model from these)
    std::vector<float> nodeVelocities(int& j0, int& nz) const;
    bool hasModel() const { return !modelVel_.empty(); }
    const GridModel& modelVelocity() const { return modelVel_; }
    const GridModel& modelDensity() const { return modelRho_; }
    // Velocity (m/s) and density (g/cm^3) ranges of the loaded model, kept from loadModel()
    std::pair<float, float> modelVelocityRange() const { return velRange_; }
    // Velocity range (m/s) the model view is coloured over (below the sea surface, model grid)
    std::pair<float, float> viewVelocityRange() const { return viewVelRange_; }
    void onModelColormap();   // p.model_colormap changed: recolour the model view
    void onSmoothBoundaries();   // p.smooth_boundaries changed: rebuild the solver's copy of the model
    // What smoothBoundaries did to the loaded model (applicable = false: not piecewise constant)
    const BoundaryStats& smoothStats() const { return smoothStats_; }
    std::pair<float, float> modelDensityRange() const { return rhoRange_; }
    // Seafloor depth (m from the top of the domain) at x: OBS placement, drawing, SEG-Y
    // Seafloor at x on the canvas (y from the top of the domain, air strip included); what the
    // solver places the OBS by. SEG-Y and reports want it below the sea surface.
    double seafloorDepth(double x) const;
    double seafloorBelowSurface(double x) const { return seafloorDepth(x) - OCEAN_Y; }

    // ── SEG-Y live recording ──
    bool segyRecording() const { return segyRecording_; }
    int segyShotsSaved() const { return segyShotNum_; }
    void segyStart(const std::string& rootFolder);   // UI already picked the folder
    void segyStop(double now);
    const std::string& segyButtonLabel(double now);

    // ── Line simulation: every shot of a line into one SEG-Y per receiver type ──
    // Station k: the main source fires at x = firstX + k * interval, with every current
    // parameter, the ship moving at the set speed through the record (the streamer moves,
    // each source stays where it fired). Each station starts from a quiet wavefield.
    //   Trad  one shot, one record.
    //   SLO   the source vessel (src_offset ahead) fires sloDelayMs() later: one blended record;
    //         the firing times of every shot go to line_slo_shots.csv.
    //   CLO   the source vessel fires when the main record ends: a second record of the
    //         recording length (streamer -> line_streamer_src.segy, OBS -> line_obs.segy).
    // Gathers are appended to line_streamer.segy / line_obs.segy in a new folder under
    // `folder`. Runs batch by batch from update(), so the UI stays live.
    struct LineSettings {
        double firstX = 0, interval = 25;
        int nShots = 1;
        Mode mode = Mode::Trad;
        std::string folder;
    };
    bool startLine(const LineSettings& s, std::string& err);
    void cancelLine();
    bool lineActive() const { return line_.active; }
    int lineShotsDone() const { return line_.shot; }
    int lineShots() const { return line_.n; }
    double lineFirstX() const { return line_.firstX; }
    bool gliding() const { return glide_.active; }   // between a finished record and the next shot
    Mode lineMode() const { return line_.mode; }
    double lineProgress() const;   // 0..1 over the whole line
    const std::string& lineFolder() const { return line_.dir; }

    // ── Parameter files ──
    std::string configJson() const;
    bool applyConfigJson(const std::string& text, std::string& err);

    NumericalStatus numericalStatus() const;
    // Expanding box for drawing (getEikonalBox(cycle_t * dt_phy) with the toggles applied)
    bool drawBox(EikBox& out) const;
    double dtPhy() const { return (SCALE / 6000.0) * p.dt; }
    // How the traces in `sismo` are stored. Sample g is the mean of the steps t_local in
    // [g k, g k + k - 1] (k = perSample). k is the largest that keeps a sample within 1 ms and
    // within a 20th of the dominant period, whatever the record length: the same wave gives the
    // same samples in a short and in a long record. (k used to be what fitted the record in 4096
    // samples: 2.7 ms at 10 s, a quarter of the period of a 50 Hz wavelet's upper band.)
    // Fixed when a shot fires; settings changed later take effect with the next one.
    struct RecordLayout {
        int ms = 0;             // record length
        double steps = 0;       // the same in time steps
        int perSample = 1;      // time steps per stored sample
        int samples = 1;        // stored samples per trace, also the stride between traces
        double dtMs = 0;        // time step (ms)
        double firstMs() const { return 0.5 * (perSample - 1) * dtMs; }   // time of sample 0 (its centre)
        double sampleMs() const { return perSample * dtMs; }
        bool operator==(const RecordLayout&) const = default;
    };
    const RecordLayout& record() const { return rec_; }
    double sismoSteps() const { return rec_.steps; }
    int sismoStepsPerSample() const { return rec_.perSample; }
    int sismoSamples() const { return rec_.samples; }
    int sismoStride() const { return rec_.samples; }
    // The settings the record on screen was made with (idle: the current ones)
    const SimParams& recordParams() const { return mode == Mode::None ? p : atShot_; }
    // SLO: how long after the ship the source vessel fires in shot n (1, 2, ...): slo_delay_ms
    // plus a random part up to slo_dither_ms. The sequence is the same in every run.
    double sloDelayMs(int shot) const;
    int sjSurf() const { return (int)std::floor(OCEAN_Y / SCALE + 1e-6); }   // OCEAN_Y is a node (regridNow)
    // Streamer from its tail to its head receiver: (N_REC - 1) receiver spacings, at most the
    // cable length (a spacing that does not divide the cable leaves the rest of it unused)
    double receiverSpan() const { return N_REC > 1 ? (N_REC - 1) * (double)p.receiver_spacing : 0.0; }
    // Solver grid: the model grid (W_sim x H_sim) with the absorbing layers outside it, padX()
    // cells left and right, padTop() above and as many below. Fields, pixels, the wave texture,
    // the eikonal box and CPU / GPU engines live on it; vsq / rho stay on the model grid.
    int gridW() const { return gW_; }
    int gridH() const { return gH_; }
    int padX() const { return padX_; }
    int padTop() const { return padT_; }
    int sjSurfGrid() const { return sjSurf() + padT_; }

    // Alerts raised by actions: problems the user must read (UI shows them in a modal, then clears)
    std::vector<std::string> alerts;
    // Confirmations (finished line, ...): the UI shows them briefly and clears them
    std::vector<std::string> notices;

    // ── State read by the UI ──
    SimParams p;
    double SCALE = 4.0;
    int W_sim = 0, H_sim = 0;
    double OCEAN_Y = 80.0;
    int N_REC = 57, N_OBS = 24;
    double sxShip = 370.0, sxSrc = 720.0;
    GeoLayout layout;
    std::vector<float> vsq;              // (v / 6000)^2 on the grid
    std::vector<float> rho;              // density on the grid, g/cm^3
    unsigned modelTex = 0;               // velocity image of an imported model (scene background)
    std::vector<float> sismo;            // last finished batch (display + SEG-Y)

    Mode mode = Mode::None, lastMode = Mode::None;
    double cycle_t = 0;
    bool paused = false, instability = false;
    int shotsMain = 0, shotsSrc = 0;
    std::vector<Shot> shots;
    double elapsedSec = 0;

    unsigned waveTex = 0;                // RGBA8 W_sim x H_sim
    bool gpuReady = false;               // the GPU engine is in use
    Engine engine = Engine::Auto;        // the choice; before init() set it directly, later with setEngine()
    // Time of one frame's batch on this grid (ms), full grid. 0: not measured, or the GPU cannot run it
    struct EngineSpeed { double cpuMs = 0, gpuMs = 0; Badge failed; };
    EngineSpeed engineSpeed() const;
    Badge badge;
    std::vector<ThreadStat> threadStats; // EMA of per-thread compute/wait (CPU bars)
    int cpuThreads() const { return cpu_.threadCount(); }
    bool usingGpu() const { return gpuReady; }

    bool eikonalBusy() const { return eikBusy_; }
    int eikonalProgress() const { return eikProgress_.load(); }

    // Tests
    CpuSolver& cpuSolver() { return cpu_; }
    GpuSolver& gpuSolver() { return gpu_; }

private:
    bool boxFor(double t_sec, EikBox& out) const;
    void regridNow();
    void rebuildEngines();           // CPU pool + GPU (N_REC / N_OBS / grid changed)
    void initGPU();                  // GPU engine for the current grid -> gpuReady, badge
    // Puts the engine to work that `engine` asks for. Auto on a grid not measured yet: measures
    // both (~0.2 s, up to 1 s if they are close) if `measure`, else the choice waits for the
    // measurement. The fields and recordings must be zero.
    void chooseEngine(bool measure);
    double measureEngine(bool gpu, double rival = 0);   // ms per frame; rival: the other engine's
    std::array<int, 3> engineKey() const { return {gW_, gH_, p.fd_order}; }
    void updateCpml();
    void computeObsPositions();
    void fillModel();                // vsq, rho, material and layout for the current geology and grid
    void pushMaterial();             // material + CPML to both engines
    void createModelTexture();
    void clearAllFields();           // P/V/psi on both engines + texture
    void clearSismoAll();
    void clearWaveTexture();
    void createWaveTexture();
    RecordLayout layoutFor(const SimParams& q) const;
    void layoutRecord();             // rec_ for the current settings; reallocates the recordings if it changed
    void beginCycle(double shipX);   // quiet field, empty record, fires the shot(s) with the ship at shipX
    void restartShot();              // a setting changed during a record
    void waitInFlight(bool apply);
    void completeBatch();
    void loopIteration();
    void submitBatch(int steps);
    void fireShot(bool main, double delay);
    void startEikonal();
    void finishEikonal();
    void waitEikonal();
    void segySnapshotAndSave();
    // One gather of the current record (streamer or OBS, of the main or the CLO source vessel's
    // shot): its samples at 1 ms and its headers, with the positions at the firing instant
    std::vector<float> gatherSamples(bool srcVessel, bool obs) const;
    SegySpec gatherSpec(bool srcVessel, bool obs) const;
    void beginLineShot();
    void lineIteration();
    void finishLine(bool ok, const std::string& why);
    void setInstability();

    CpuSolver cpu_;
    GpuSolver gpu_;
    bool glAvailable_ = false, gpuCapable_ = false;
    std::string gpuRenderer_, gpuReason_;
    long long maxSsbo_ = 0;
    std::map<std::array<int, 3>, EngineSpeed> speeds_;   // measured so far, by engineKey()
    double unmeasuredSince_ = -1;    // idle on an unmeasured grid since (the slider may still move)

    std::vector<float> bx_, ax_, bz_, az_;
    GridModel modelVel_, modelRho_;
    GridModel modelVelS_;             // modelVel_ with smoothed boundaries (empty: use modelVel_)
    GridModel modelRhoS_;             // its density, when no density model is loaded (empty: Gardner)
    BoundaryStats smoothStats_;
    void rebuildSmoothModel();
    Material mat_;
    double vmaxNorm_ = 0.68, vminMs_ = 1500.0;   // model extremes (CPML damping, CFL / dispersion status)
    std::vector<float> obsX_, obsY_;
    std::vector<float> obsXg_, obsYg_;         // OBS on the solver grid (metres from its corner)
    std::vector<float> vsqG_, rhoG_;           // model carried out into the absorbing pads
    int gW_ = 0, gH_ = 0, padX_ = 0, padT_ = 0, padB_ = 0;
    std::pair<float, float> velRange_{0, 0}, rhoRange_{0, 0}, viewVelRange_{1500, 1500};
    double accumulated_ = 0;
    double simTime_ = 0;             // simulated seconds since the cycle start (expanding-box clock; survives dt changes)

    // In-flight batch
    struct InFlight {
        bool active = false, gpu = false;
        int steps = 0;
        double dtPhy = 0;
        double sxShip = 0, sxSrc = 0;
        BatchJob job;
        std::vector<SampleRow> rows;   // of the recordings that it adds to
    } inflight_;
    std::vector<StepData> stepData_;
    SourcePulse pulse_;              // injected source time function (rebuilt when wavelet / f change)
    EikBox batchBox_;
    int pendingSteps_ = 0;           // batch waiting for the eikonal solve

    // Eikonal
    Eikonal eik_;
    bool eikDirty_ = false, eikBusy_ = false;
    std::future<void> eikFuture_;
    std::atomic<int> eikProgress_{0};

    // Debounced regrid
    bool regridPending_ = false;
    double regridAt_ = 0;

    // SEG-Y
    bool segyRecording_ = false, segyShotSaved_ = false;
    std::string segyDir_;
    int segyShotNum_ = 0;
    std::string segyLabel_;
    double segyLabelRevertAt_ = -1;

    std::vector<uint32_t> zeroTex_;

    // Current shot cycle
    RecordLayout rec_;
    SimParams atShot_;               // the settings it started with
    double cycleShipX_ = 0;          // ship x when it started
    double switchStep_ = 0;          // step at which the CLO source vessel fires / the next shot is due (inf: never)
    int shotsBefore_[2] = {0, 0};    // shotsMain, shotsSrc when it started
    bool restart_ = false;           // the grid was rebuilt under it
    std::optional<double> restartX_; // the ship was moved there by hand under it
    struct Fired { double srcX = 0, headX = 0, delayMs = 0; } fired_[2];   // main, source vessel: source and cable head x at firing
    std::vector<float> obsMain_;     // CLO: OBS recordings at the end of the main record

    mutable struct StatusCache {     // numericalStatus(): the distortion is an integral over the spectrum
        int order = -1;
        Wavelet wavelet{};
        double freq = 0, dt = 0, dh = 0, vmin = 0, vmax = 0;
        double fTop = 0, distortion = 0, dhSuggest = 0, dtSuggest = 0;
    } status_;

    // Line simulation
    struct LineJob {
        bool active = false;
        int shot = 0, n = 0;            // shots finished, shots planned
        double firstX = 0, interval = 25;
        Mode mode = Mode::Trad;
        int phase = 0;                  // CLO: 0 main record, 1 source-vessel record
        double savedShipX = 0;
        std::string dir;
        SegyLineWriter streamer, streamerSrc, obs;
    } line_;
    bool appendLineGathers(bool srcVessel, std::string& err);
    void writeLineExtras();

    // Skipping the idle part of a live shot cycle: the record is complete but the ship has not
    // yet sailed one shot interval. The wave field is cleared and the ship glides the rest of
    // the way in kGlideSec of real time; the cycle then continues at `target` (next shot, or
    // the CLO source vessel's shot) exactly where sailing in real time would have reached it.
    struct Glide {
        bool active = false;
        double t0 = 0, fromX = 0, toX = 0, target = 0;
        bool fireSrc = false;           // CLO: the source vessel fires at the end
    } glide_;
    double now_ = 0;
    bool glideStep();                   // true while gliding (no wave steps this frame)
    double cycleSwitchStep() const;
};
