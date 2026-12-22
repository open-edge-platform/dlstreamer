/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "g3dinference.h"

#include "gmutex_lock_guard.h"
#include <dlstreamer/gst/metadata/g3d_lidar_meta.h>
#include <dlstreamer/gst/metadata/g3d_od_mtd.h>
#include <gst/analytics/analytics.h>
#include <nlohmann/json.hpp>
#include <openvino/openvino.hpp>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

GST_DEBUG_CATEGORY_STATIC(gst_g3d_inference_debug);
#define GST_CAT_DEFAULT gst_g3d_inference_debug

using json = nlohmann::json;

enum {
    PROP_0,
    PROP_CONFIG,
    PROP_DEVICE,
    PROP_MODEL_TYPE,
    PROP_SCORE_THRESHOLD,
    PROP_NIREQ,
};

namespace {

constexpr const char *DEFAULT_DEVICE = "CPU";
constexpr const char *SUPPORTED_DEVICE_CPU = "CPU";
constexpr const char *SUPPORTED_DEVICE_GPU = "GPU";
constexpr const char *DEFAULT_MODEL_TYPE = "pointpillars";
constexpr float DEFAULT_SCORE_THRESHOLD = 0.7f;
constexpr size_t POINT_SIZE = 4;
constexpr size_t DETECTION_RECORD_SIZE = 9;
constexpr const char *POINTS_INPUT = "points";
constexpr const char *NUM_POINTS_INPUT = "num_points";
constexpr const char *DETECTIONS_OUTPUT = "detections";
constexpr guint DEFAULT_NIREQ = 0; /* 0 = derive from the compiled model */
constexpr guint MAX_NIREQ = 1024;

bool is_supported_device(const gchar *device) {
    if (!device || !*device)
        return false;

    if (g_ascii_strcasecmp(device, SUPPORTED_DEVICE_CPU) == 0)
        return true;

    if (g_ascii_strncasecmp(device, SUPPORTED_DEVICE_GPU, strlen(SUPPORTED_DEVICE_GPU)) != 0)
        return false;

    const gchar *suffix = device + strlen(SUPPORTED_DEVICE_GPU);
    if (*suffix == '\0')
        return true;

    if (*suffix != '.')
        return false;

    ++suffix;
    if (!g_ascii_isdigit(*suffix))
        return false;

    while (*suffix) {
        if (!g_ascii_isdigit(*suffix))
            return false;
        ++suffix;
    }

    return true;
}

#ifdef __linux__
struct OriginalAffinity {
    cpu_set_t *set = nullptr;
    size_t size = 0;
};

OriginalAffinity &original_affinity() {
    static OriginalAffinity affinity;
    return affinity;
}

void capture_original_affinity() {
    constexpr int MAX_SUPPORTED_CPUS = 4096;
    OriginalAffinity &affinity = original_affinity();

    cpu_set_t *set = CPU_ALLOC(MAX_SUPPORTED_CPUS);
    if (!set)
        return;

    const size_t size = CPU_ALLOC_SIZE(MAX_SUPPORTED_CPUS);
    if (sched_getaffinity(0, size, set) != 0) {
        GST_WARNING("Failed to read CPU affinity; g3dinference workers keep the affinity they inherit");
        CPU_FREE(set);
        return;
    }

    affinity.set = set;
    affinity.size = size;
}
#endif

struct InferChain {
    ov::InferRequest request;
    ov::Tensor points;
    ov::Tensor num_points;
    ov::Tensor detections;
};

struct Detection {
    float x;
    float y;
    float z;
    float length;
    float width;
    float height;
    float yaw;
    gint class_id;
    float score;
};

/* Bounded work queue feeding the worker pool. pop() blocks while empty and
 * returns false once stop() has been called and the backlog is drained, which
 * is how workers are woken up for shutdown. push() blocks while the queue holds
 * @limit items, giving the streaming thread backpressure instead of letting an
 * unbounded backlog build up. */
class TaskQueue {
  public:
    /* Invoked on a worker thread with that worker's private InferChain. */
    using Task = std::function<void(InferChain &)>;

    void set_limit(size_t limit) {
        std::lock_guard<std::mutex> lock(_mutex);
        _limit = limit;
    }

    bool push(Task task) {
        {
            std::unique_lock<std::mutex> lock(_mutex);
            _not_full.wait(lock, [this] { return _stopped || _unblocked || _limit == 0 || _tasks.size() < _limit; });
            if (_stopped || _unblocked)
                return false;
            _tasks.push_back(std::move(task));
        }
        _not_empty.notify_one();
        return true;
    }

    bool pop(Task &task) {
        std::unique_lock<std::mutex> lock(_mutex);
        _not_empty.wait(lock, [this] { return _stopped || !_tasks.empty(); });
        if (_tasks.empty())
            return false;
        task = std::move(_tasks.front());
        _tasks.pop_front();
        lock.unlock();
        _not_full.notify_one();
        /* unique_lock tracks its own ownership: the explicit unlock() above
         * leaves the guard disengaged, so the destructor running here does not
         * unlock the mutex a second time. */
        // coverity[double_unlock]
        return true;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _stopped = true;
        }
        _not_empty.notify_all();
        _not_full.notify_all();
    }

    /* Release a submitter that is blocked because the queue is full, and reject
     * further submissions until set_unblocked(false). FLUSH_START arrives on a
     * different thread than the blocked streaming thread, so this is what lets
     * a flush through when downstream has stalled the workers. */
    void set_unblocked(bool unblocked) {
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _unblocked = unblocked;
        }
        _not_full.notify_all();
    }

  private:
    std::deque<Task> _tasks;
    std::mutex _mutex;
    std::condition_variable _not_empty;
    std::condition_variable _not_full;
    size_t _limit = 0;
    bool _stopped = false;
    bool _unblocked = false;
};

class PointPillarsRuntime {
  public:
    PointPillarsRuntime() = default;

    /* Owns the worker threads and their InferChain pool, so it is neither
     * copyable nor movable: a copy would run shutdown() twice over the same
     * threads. */
    PointPillarsRuntime(const PointPillarsRuntime &) = delete;
    PointPillarsRuntime &operator=(const PointPillarsRuntime &) = delete;
    PointPillarsRuntime(PointPillarsRuntime &&) = delete;
    PointPillarsRuntime &operator=(PointPillarsRuntime &&) = delete;

    ~PointPillarsRuntime() {
        shutdown();
    }

    /* Number of frames that may be in flight concurrently. */
    size_t concurrency() const {
        return _chains.size();
    }

    /* Hand @task to the worker pool. The task receives the calling worker's
     * private InferChain. Blocks while every worker is busy and the queue is
     * full, which throttles the streaming thread. Returns false if the pool is
     * shutting down. */
    bool submit(TaskQueue::Task task) {
        return _queue.push(std::move(task));
    }

    /* See TaskQueue::set_unblocked(). Used to break a full queue during flush. */
    void set_submit_unblocked(bool unblocked) {
        _queue.set_unblocked(unblocked);
    }

    void shutdown() {
        /* stop() releases both submitters blocked on a full queue and workers
         * blocked waiting for work, so the joins below cannot hang. */
        _queue.stop();
        for (std::thread &worker : _workers) {
            if (worker.joinable())
                worker.join();
        }
        _workers.clear();
    }

    void load(const std::string &config_path, const std::string &device, guint nireq) {
        std::ifstream stream(config_path);
        if (!stream)
            throw std::runtime_error("Failed to open config: " + config_path);

        json config_json;
        stream >> config_json;

        for (const char *legacy_key : {"voxel_model", "nn_model", "postproc_model"}) {
            if (config_json.contains(legacy_key))
                throw std::runtime_error("Config '" + config_path + "' uses the removed '" + legacy_key +
                                         "' entry. g3dinference now loads a single embedded PointPillars model; "
                                         "set 'model', 'extension_lib' and, for GPU, 'gpu_kernels_config'.");
        }

        const std::filesystem::path config_dir = std::filesystem::path(config_path).parent_path();
        auto resolve_path = [&config_dir](const std::string &path_str) {
            const std::filesystem::path path(path_str);
            if (path.is_absolute())
                return path.lexically_normal().string();
            return (config_dir / path).lexically_normal().string();
        };

        const bool on_gpu =
            g_ascii_strncasecmp(device.c_str(), SUPPORTED_DEVICE_GPU, strlen(SUPPORTED_DEVICE_GPU)) == 0;
        const std::string model_path = resolve_path(config_json.at("model").get<std::string>());
        const std::string extension_lib = resolve_path(config_json.at("extension_lib").get<std::string>());

        ov::AnyMap compile_config = {
            {ov::hint::performance_mode.name(), ov::hint::PerformanceMode::THROUGHPUT},
            {ov::hint::execution_mode.name(), ov::hint::ExecutionMode::ACCURACY},
        };

        if (on_gpu) {
            if (!config_json.contains("gpu_kernels_config"))
                throw std::runtime_error("Config '" + config_path + "' has no 'gpu_kernels_config', required for " +
                                         device);
            compile_config["CONFIG_FILE"] = resolve_path(config_json.at("gpu_kernels_config").get<std::string>());
            /* THROUGHPUT would auto-batch the model, which its fixed-shape custom ops reject. */
            compile_config[ov::hint::allow_auto_batching.name()] = false;
        } else {
            /* Pinning would bind every worker to the same core. */
            compile_config[ov::hint::enable_cpu_pinning.name()] = false;
        }

        if (nireq > 0)
            compile_config[ov::hint::num_requests.name()] = static_cast<uint32_t>(nireq);

        _core.add_extension(extension_lib);
        std::shared_ptr<ov::Model> model = _core.read_model(model_path);
        _max_points = port_shape(model->inputs(), POINTS_INPUT, ov::element::f32,
                                 {ov::Dimension::dynamic(), POINT_SIZE}, model_path)[0];
        port_shape(model->inputs(), NUM_POINTS_INPUT, ov::element::i32, {1}, model_path);
        _max_detections = port_shape(model->outputs(), DETECTIONS_OUTPUT, ov::element::f32,
                                     {ov::Dimension::dynamic(), DETECTION_RECORD_SIZE}, model_path)[0];
        _compiled = _core.compile_model(model, device, compile_config);

        const size_t pool_size = resolve_pool_size(nireq);
        _chains.reserve(pool_size);
        for (size_t i = 0; i < pool_size; ++i) {
            auto chain = std::make_unique<InferChain>();
            chain->request = _compiled.create_infer_request();
            chain->points = chain->request.get_tensor(POINTS_INPUT);
            chain->num_points = chain->request.get_tensor(NUM_POINTS_INPUT);
            chain->detections = chain->request.get_tensor(DETECTIONS_OUTPUT);
            _chains.push_back(std::move(chain));
        }

        /* Allow one queued frame per worker on top of the in-flight ones, so a
         * worker finishing a frame always has the next one ready to start. */
        _queue.set_limit(pool_size * 2);
        for (size_t i = 0; i < pool_size; ++i) {
            InferChain *chain = _chains[i].get();
            _workers.emplace_back([this, chain] { worker_loop(*chain); });
        }
    }

    std::vector<Detection> infer(InferChain &chain, const float *points, size_t point_count, float score_threshold) {
        if (point_count == 0)
            return {};

        if (point_count > _max_points) {
            if (!_truncation_reported.exchange(true))
                GST_WARNING("Point cloud has %zu points, the model accepts %zu; extra points are dropped", point_count,
                            _max_points);
            point_count = _max_points;
        }

        std::memcpy(chain.points.data<float>(), points, point_count * POINT_SIZE * sizeof(float));
        chain.num_points.data<int32_t>()[0] = static_cast<int32_t>(point_count);
        chain.request.infer();

        const float *records = chain.detections.data<const float>();
        std::vector<Detection> detections;
        for (size_t i = 0; i < _max_detections; ++i) {
            const float *r = records + i * DETECTION_RECORD_SIZE;
            const float score = r[8];
            if (score <= 0.f)
                break;
            if (score < score_threshold)
                continue;

            int32_t class_id;
            std::memcpy(&class_id, &r[7], sizeof(class_id));
            detections.push_back({r[0], r[1], r[2], r[3], r[4], r[5], r[6], class_id, score});
        }
        return detections;
    }

  private:
    /* Each worker owns @chain for its whole lifetime, so no ov::InferRequest is
     * ever used by two threads at once and no locking is needed around it. */
    void worker_loop(InferChain &chain) {
        reset_thread_affinity();

        TaskQueue::Task task;
        while (_queue.pop(task)) {
            task(chain);
            task = nullptr;
        }
    }

    /* Undo any CPU pinning inherited from the thread that spawned this worker.
     *
     * The OpenVINO CPU plugin pins the thread that compiles/creates a request,
     * and std::thread inherits the creator's affinity mask. Without this reset
     * every worker ends up bound to the same single core, so the pool serializes
     * on one CPU while the rest of the machine sits idle. */
    static void reset_thread_affinity() {
#ifdef __linux__
        const OriginalAffinity &original = original_affinity();
        if (!original.set)
            return;

        if (pthread_setaffinity_np(pthread_self(), original.size, original.set) != 0)
            GST_WARNING("Failed to reset worker thread CPU affinity; inference may be confined to one core");
#endif
    }

    size_t resolve_pool_size(guint nireq) const {
        if (nireq > 0)
            return nireq;

        try {
            const auto optimal = _compiled.get_property(ov::optimal_number_of_infer_requests);
            if (optimal > 0)
                return static_cast<size_t>(optimal);
        } catch (const std::exception &e) {
            GST_WARNING("Failed to query optimal_number_of_infer_requests (%s), falling back to 1 request", e.what());
        }
        return 1;
    }

    static ov::Shape port_shape(const std::vector<ov::Output<ov::Node>> &ports, const char *name,
                                ov::element::Type type, const ov::PartialShape &expected,
                                const std::string &model_path) {
        for (const ov::Output<ov::Node> &port : ports) {
            if (!port.get_names().count(name))
                continue;

            const ov::PartialShape &shape = port.get_partial_shape();
            if (port.get_element_type() != type || !shape.is_static() || !expected.compatible(shape))
                throw std::runtime_error("Model '" + model_path + "' port '" + name + "' is " +
                                         port.get_element_type().get_type_name() + " " + shape.to_string() +
                                         ", expected " + type.get_type_name() + " " + expected.to_string());
            return shape.to_shape();
        }
        throw std::runtime_error("Model '" + model_path + "' has no '" + name +
                                 "' port; expected an embedded PointPillars model with inputs 'points', "
                                 "'num_points' and output 'detections'");
    }

    ov::Core _core;
    ov::CompiledModel _compiled;
    size_t _max_points = 0;
    size_t _max_detections = 0;
    std::atomic<bool> _truncation_reported{false};

    /* One chain per worker thread, indexed by worker. */
    std::vector<std::unique_ptr<InferChain>> _chains;

    TaskQueue _queue;
    std::vector<std::thread> _workers;
};

LidarMeta *get_lidar_meta(GstBuffer *buffer) {
    return reinterpret_cast<LidarMeta *>(gst_buffer_get_meta(buffer, LIDAR_META_API_TYPE));
}

PointPillarsRuntime *get_runtime(GstG3DInference *filter) {
    return reinterpret_cast<PointPillarsRuntime *>(filter->runtime);
}

GstClockTime get_exit_g3dinference_timestamp(GstG3DInference *filter) {
    if (GstClock *clock = gst_element_get_clock(GST_ELEMENT(filter))) {
        GstClockTime timestamp = gst_clock_get_time(clock);
        GST_DEBUG_OBJECT(filter, "exit_g3dinference_timestamp from element clock: %" GST_TIME_FORMAT,
                         GST_TIME_ARGS(timestamp));
        gst_object_unref(clock);
        return timestamp;
    }

    GstClockTime timestamp = gst_util_get_timestamp();
    GST_DEBUG_OBJECT(filter, "exit_g3dinference_timestamp from gst_util_get_timestamp: %" GST_TIME_FORMAT,
                     GST_TIME_ARGS(timestamp));
    return timestamp;
}

/* PointPillars' theta -> GstAnalytics3DODMtd yaw. PointPillars (KITTI lidar
 * frame) lays w along the box's local x and l along its local y and rotates by
 * -theta, so the length axis points along (sin theta, cos theta). The mtd's yaw
 * is the counter-clockwise angle of the length axis from +x, i.e.
 * pi/2 - theta, wrapped to [-pi, pi). */
float pointpillars_yaw(float theta) {
    const double pi = 3.14159265358979323846;
    double yaw = std::fmod(pi / 2.0 - theta + pi, 2.0 * pi);
    if (yaw < 0.0)
        yaw += 2.0 * pi;
    return static_cast<float>(yaw - pi);
}

size_t emit_3d_od_mtds(GstAnalyticsRelationMeta *rmeta, const std::vector<Detection> &detections) {
    size_t written = 0;
    for (size_t i = 0; i < detections.size(); ++i) {
        const Detection &d = detections[i];
        GstAnalytics3DODMtd mtd;
        if (gst_analytics_relation_meta_add_3d_od_mtd(rmeta, d.x, d.y, d.z, d.length, d.width, d.height,
                                                      pointpillars_yaw(d.yaw), /*pitch=*/0.f, /*roll=*/0.f, d.class_id,
                                                      d.score, GST_ANALYTICS_3D_SENSOR_LIDAR, &mtd)) {
            ++written;
        } else {
            GST_WARNING("Failed to add GstAnalytics3DODMtd for detection %zu/%zu", i, detections.size());
        }
    }
    return written;
}

/* One in-flight frame. Created on the streaming thread in submission order,
 * completed on a worker thread. The buffer stays mapped until the worker is
 * done reading the point cloud out of it. */
struct PendingFrame {
    GstBuffer *buffer = nullptr;
    GstMapInfo map_info = {};
    bool mapped = false;
    /* Written by the worker that finishes this frame, read by whichever thread
     * drains the queue, so it has to be atomic. */
    std::atomic<bool> ready{false};
    GstFlowReturn status = GST_FLOW_OK;
    std::string error;

    void unmap() {
        if (mapped) {
            gst_buffer_unmap(buffer, &map_info);
            mapped = false;
        }
    }
};

using PendingFramePtr = std::shared_ptr<PendingFrame>;

/* Keeps output in submission order while frames complete out of order.
 * Completed frames are only released once every frame ahead of them has also
 * completed, mirroring the queue in gvainference. */
class OutputQueue {
  public:
    void push(PendingFramePtr frame) {
        std::lock_guard<std::mutex> lock(_mutex);
        _frames.push_back(std::move(frame));
    }

    /* Detach the leading run of completed frames. Anything after the first
     * still-running frame stays queued to preserve ordering. */
    std::list<PendingFramePtr> take_ready() {
        std::list<PendingFramePtr> ready;
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = std::find_if(_frames.begin(), _frames.end(),
                               [](const PendingFramePtr &f) { return !f->ready.load(std::memory_order_acquire); });
        ready.splice(ready.begin(), _frames, _frames.begin(), it);
        /* Frames taken here are still owned by the caller until it reports back
         * via finish(), so the queue is not considered drained yet. */
        _unfinished += ready.size();
        return ready;
    }

    /* Drop everything still queued, unmapping and unreffing as we go. Used on
     * flush, where in-flight results are discarded rather than pushed. */
    std::list<PendingFramePtr> take_all() {
        std::list<PendingFramePtr> all;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            all.swap(_frames);
        }
        _drained.notify_all();
        return all;
    }

    /* True if the frame at the head of the queue has completed, i.e. there is
     * something take_ready() would hand out. */
    bool has_ready() {
        std::lock_guard<std::mutex> lock(_mutex);
        return !_frames.empty() && _frames.front()->ready.load(std::memory_order_acquire);
    }

    /* Called once the caller of take_ready() has finished disposing of @count
     * frames (pushed or discarded). */
    void finish(size_t count) {
        if (count == 0)
            return;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _unfinished -= count;
        }
        _drained.notify_all();
    }

    /* Waits until nothing is queued and nothing is still being pushed. */
    void wait_until_drained() {
        std::unique_lock<std::mutex> lock(_mutex);
        _drained.wait(lock, [this] { return _frames.empty() && _unfinished == 0; });
    }

  private:
    std::list<PendingFramePtr> _frames;
    size_t _unfinished = 0;
    std::mutex _mutex;
    std::condition_variable _drained;
};

/* Element-owned async state. Allocated for the lifetime of the element so the
 * public C struct only needs an opaque pointer. */
struct G3DInferenceAsyncState {
    OutputQueue queue;
    std::mutex push_mutex; /* serializes gst_pad_push across worker threads */
    std::atomic<bool> flushing{false};
    std::atomic<GstFlowReturn> last_flow{GST_FLOW_OK};

    /* Number of frames submitted to the pool but not yet processed. */
    int in_flight = 0;
    std::mutex in_flight_mutex;
    std::condition_variable in_flight_idle;

    void begin_frame() {
        std::lock_guard<std::mutex> lock(in_flight_mutex);
        ++in_flight;
    }

    void end_frame() {
        {
            std::lock_guard<std::mutex> lock(in_flight_mutex);
            --in_flight;
        }
        in_flight_idle.notify_all();
    }

    void wait_idle() {
        std::unique_lock<std::mutex> lock(in_flight_mutex);
        in_flight_idle.wait(lock, [this] { return in_flight == 0; });
    }
};

G3DInferenceAsyncState *get_async_state(GstG3DInference *filter) {
    return reinterpret_cast<G3DInferenceAsyncState *>(filter->async_state);
}

/* Release a frame without pushing it: unmap, unref, drop. */
void discard_frame(const PendingFramePtr &frame) {
    frame->unmap();
    if (frame->buffer) {
        gst_buffer_unref(frame->buffer);
        frame->buffer = nullptr;
    }
}

/* Push every frame whose turn has come. Runs on whichever worker thread
 * completed the head of the queue; the push mutex keeps two workers from
 * interleaving pushes. */
void push_ready_frames(GstG3DInference *filter) {
    G3DInferenceAsyncState *state = get_async_state(filter);

    /* Only one thread pushes at a time, but a worker that loses the race must
     * not block behind the pusher -- otherwise every worker ends up serialized
     * on this mutex and the pool degenerates to a single active thread. The
     * winner re-checks the queue after releasing the lock (see the retry
     * below), so frames handed over by a losing worker are still pushed. */
    std::unique_lock<std::mutex> push_lock(state->push_mutex, std::try_to_lock);
    if (!push_lock.owns_lock())
        return;

    for (;;) {
        std::list<PendingFramePtr> ready = state->queue.take_ready();
        if (ready.empty()) {
            /* Drop the lock, then look once more: a worker may have marked a
             * frame ready between take_ready() and the unlock, and seen the
             * mutex held so skipped its own push. Re-acquiring closes that
             * window; if there is still nothing, we are genuinely done. */
            push_lock.unlock();
            if (!state->queue.has_ready()) {
                /* unique_lock tracks its own ownership: the explicit unlock()
                 * above leaves the guard disengaged, so the destructor running
                 * here does not unlock the mutex a second time. */
                // coverity[double_unlock]
                return;
            }
            push_lock.lock();
            continue;
        }

        const size_t count = ready.size();
        for (const PendingFramePtr &frame : ready) {
            frame->unmap();

            if (state->flushing.load() || frame->status == GST_FLOW_FLUSHING) {
                discard_frame(frame);
                continue;
            }

            if (frame->status != GST_FLOW_OK) {
                GST_ELEMENT_ERROR(filter, STREAM, FAILED, ("Failed to process LiDAR buffer"),
                                  ("%s", frame->error.c_str()));
                state->last_flow.store(frame->status);
                discard_frame(frame);
                continue;
            }

            GstBuffer *buffer = frame->buffer;
            frame->buffer = nullptr;
            GstFlowReturn ret = gst_pad_push(GST_BASE_TRANSFORM_SRC_PAD(filter), buffer);
            if (ret != GST_FLOW_OK) {
                /* FLUSHING/EOS are normal shutdown outcomes, not errors. */
                if (ret != GST_FLOW_FLUSHING && ret != GST_FLOW_EOS)
                    GST_WARNING_OBJECT(filter, "gst_pad_push returned %s", gst_flow_get_name(ret));
                state->last_flow.store(ret);
            }
        }

        /* Only now are these frames fully disposed of, so a concurrent EOS
         * drain may stop waiting on them. */
        state->queue.finish(count);
    }
}

/* Block until every submitted frame has been processed AND pushed downstream.
 *
 * The queue tracks frames that have been handed to a pusher but not yet
 * disposed of, so this returns only once the tail of the stream has actually
 * left the element -- which is what keeps EOS from overtaking it. Workers do
 * the pushing, so this thread only waits. */
void drain_pending(GstG3DInference *filter) {
    G3DInferenceAsyncState *state = get_async_state(filter);
    if (!state)
        return;

    /* Wait for the workers to finish computing, then push what they produced
     * from this thread. Workers use try_lock and give up if another thread is
     * already pushing, so the last completions may have left frames queued with
     * nobody to push them -- this thread takes that job. */
    state->wait_idle();
    push_ready_frames(filter);
    state->queue.wait_until_drained();
}

/* Block until no worker is still executing a frame. Unlike drain_pending() this
 * does not require the frames to be pushed, so it is safe to call while
 * flushing (where results are dropped rather than pushed downstream). */
void wait_for_in_flight(GstG3DInference *filter) {
    if (G3DInferenceAsyncState *state = get_async_state(filter))
        state->wait_idle();
}

} // namespace

static GstStaticPadTemplate sink_template =
    GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS, GST_STATIC_CAPS("application/x-lidar"));

static GstStaticPadTemplate src_template =
    GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS("application/x-lidar"));

static void gst_g3d_inference_set_property(GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec);
static void gst_g3d_inference_get_property(GObject *object, guint prop_id, GValue *value, GParamSpec *pspec);
static void gst_g3d_inference_finalize(GObject *object);
static gboolean gst_g3d_inference_start(GstBaseTransform *trans);
static gboolean gst_g3d_inference_stop(GstBaseTransform *trans);
static GstFlowReturn gst_g3d_inference_transform_ip(GstBaseTransform *trans, GstBuffer *buffer);
static GstFlowReturn gst_g3d_inference_generate_output(GstBaseTransform *trans, GstBuffer **outbuf);
static gboolean gst_g3d_inference_sink_event(GstBaseTransform *trans, GstEvent *event);
static GstCaps *gst_g3d_inference_transform_caps(GstBaseTransform *trans, GstPadDirection direction, GstCaps *caps,
                                                 GstCaps *filter);

G_DEFINE_TYPE(GstG3DInference, gst_g3d_inference, GST_TYPE_BASE_TRANSFORM);

static void gst_g3d_inference_class_init(GstG3DInferenceClass *klass) {
    GObjectClass *gobject_class = G_OBJECT_CLASS(klass);
    GstElementClass *gstelement_class = GST_ELEMENT_CLASS(klass);
    GstBaseTransformClass *base_transform_class = GST_BASE_TRANSFORM_CLASS(klass);

    GST_DEBUG_CATEGORY_INIT(gst_g3d_inference_debug, "g3dinference", 0, "3D LiDAR inference element");
#ifdef __linux__
    capture_original_affinity();
#endif

    gobject_class->set_property = gst_g3d_inference_set_property;
    gobject_class->get_property = gst_g3d_inference_get_property;
    gobject_class->finalize = gst_g3d_inference_finalize;

    g_object_class_install_property(gobject_class, PROP_CONFIG,
                                    g_param_spec_string("config", "Config",
                                                        "Path to PointPillars OpenVINO JSON configuration", NULL,
                                                        (GParamFlags)(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class, PROP_DEVICE,
        g_param_spec_string("device", "Device", "OpenVINO device for the model. Supported values: CPU, GPU, GPU.<id>",
                            DEFAULT_DEVICE, (GParamFlags)(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(gobject_class, PROP_MODEL_TYPE,
                                    g_param_spec_string("model-type", "Model Type", "3D detector model type",
                                                        DEFAULT_MODEL_TYPE,
                                                        (GParamFlags)(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    g_object_class_install_property(
        gobject_class, PROP_SCORE_THRESHOLD,
        g_param_spec_float("score-threshold", "Score Threshold",
                           "Drop detections below this score (0 keeps all model output). "
                           "Setting it while playing applies from the next buffer",
                           0.0, 1.0, DEFAULT_SCORE_THRESHOLD,
                           (GParamFlags)(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_PLAYING)));

    g_object_class_install_property(
        gobject_class, PROP_NIREQ,
        g_param_spec_uint("nireq", "NIReq",
                          "Number of inference requests processed concurrently. Frames are kept in flight across "
                          "this many requests while output order is preserved. 0 derives the value from the "
                          "compiled network",
                          0, MAX_NIREQ, DEFAULT_NIREQ, (GParamFlags)(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)));

    gst_element_class_set_static_metadata(
        gstelement_class, "G3D Inference", "Filter/Analyzer",
        "Runs PointPillars inference on LiDAR point clouds and attaches tensor metadata", "Intel Corporation");

    gst_element_class_add_static_pad_template(gstelement_class, &sink_template);
    gst_element_class_add_static_pad_template(gstelement_class, &src_template);

    base_transform_class->start = GST_DEBUG_FUNCPTR(gst_g3d_inference_start);
    base_transform_class->stop = GST_DEBUG_FUNCPTR(gst_g3d_inference_stop);
    base_transform_class->transform_ip = GST_DEBUG_FUNCPTR(gst_g3d_inference_transform_ip);
    base_transform_class->generate_output = GST_DEBUG_FUNCPTR(gst_g3d_inference_generate_output);
    base_transform_class->sink_event = GST_DEBUG_FUNCPTR(gst_g3d_inference_sink_event);
    base_transform_class->transform_caps = GST_DEBUG_FUNCPTR(gst_g3d_inference_transform_caps);
}

static void gst_g3d_inference_init(GstG3DInference *filter) {
    filter->config = NULL;
    filter->device = g_strdup(DEFAULT_DEVICE);
    filter->model_type = g_strdup(DEFAULT_MODEL_TYPE);
    filter->nireq = DEFAULT_NIREQ;
    /* Object is under construction; no other thread can reference it yet, so
     * the mutex-protected state is initialised without taking the lock (the
     * mutex itself is only initialised below). */
    // coverity[missing_lock]
    filter->initialized = FALSE;
    filter->runtime = NULL;
    filter->async_state = new G3DInferenceAsyncState();

    g_mutex_init(&filter->mutex);
    {
        /* Uncontended here; taken so score_threshold is written under the mutex everywhere. */
        GMutexLockGuard lock(&filter->mutex);
        filter->score_threshold = DEFAULT_SCORE_THRESHOLD;
    }
    gst_base_transform_set_in_place(GST_BASE_TRANSFORM(filter), TRUE);
}

static void gst_g3d_inference_finalize(GObject *object) {
    GstG3DInference *filter = GST_G3D_INFERENCE(object);

    delete get_runtime(filter);
    filter->runtime = NULL;
    delete get_async_state(filter);
    filter->async_state = NULL;

    g_clear_pointer(&filter->config, g_free);
    g_clear_pointer(&filter->device, g_free);
    g_clear_pointer(&filter->model_type, g_free);
    g_mutex_clear(&filter->mutex);

    G_OBJECT_CLASS(gst_g3d_inference_parent_class)->finalize(object);
}

static void gst_g3d_inference_set_property(GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec) {
    GstG3DInference *filter = GST_G3D_INFERENCE(object);

    switch (prop_id) {
    case PROP_CONFIG:
        g_free(filter->config);
        filter->config = g_value_dup_string(value);
        break;
    case PROP_DEVICE:
        g_free(filter->device);
        filter->device = g_value_dup_string(value);
        break;
    case PROP_MODEL_TYPE:
        g_free(filter->model_type);
        filter->model_type = g_value_dup_string(value);
        break;
    case PROP_SCORE_THRESHOLD: {
        /* The streaming thread reads it under the same mutex for every buffer. */
        GMutexLockGuard lock(&filter->mutex);
        filter->score_threshold = g_value_get_float(value);
        break;
    }
    case PROP_NIREQ:
        filter->nireq = g_value_get_uint(value);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
        break;
    }
}

static void gst_g3d_inference_get_property(GObject *object, guint prop_id, GValue *value, GParamSpec *pspec) {
    GstG3DInference *filter = GST_G3D_INFERENCE(object);

    switch (prop_id) {
    case PROP_CONFIG:
        g_value_set_string(value, filter->config);
        break;
    case PROP_DEVICE:
        g_value_set_string(value, filter->device);
        break;
    case PROP_MODEL_TYPE:
        g_value_set_string(value, filter->model_type);
        break;
    case PROP_SCORE_THRESHOLD: {
        GMutexLockGuard lock(&filter->mutex);
        g_value_set_float(value, filter->score_threshold);
        break;
    }
    case PROP_NIREQ:
        g_value_set_uint(value, filter->nireq);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
        break;
    }
}

static gboolean gst_g3d_inference_start(GstBaseTransform *trans) {
    GstG3DInference *filter = GST_G3D_INFERENCE(trans);

    if (!filter->config || !*filter->config) {
        GST_ELEMENT_ERROR(filter, RESOURCE, SETTINGS, ("Property 'config' is required"), (nullptr));
        return FALSE;
    }

    if (g_ascii_strcasecmp(filter->model_type, DEFAULT_MODEL_TYPE) != 0) {
        GST_ELEMENT_ERROR(filter, RESOURCE, SETTINGS, ("Unsupported model type: %s", filter->model_type), (nullptr));
        return FALSE;
    }

    if (!is_supported_device(filter->device)) {
        GST_ELEMENT_ERROR(filter, RESOURCE, SETTINGS,
                          ("Unsupported device: %s. Supported values: CPU, GPU, GPU.<id>",
                           filter->device ? filter->device : "<null>"),
                          (nullptr));
        return FALSE;
    }

    try {
        /* Held by unique_ptr until load() has succeeded: load() compiles the
         * models and may throw, and the raw pointer would otherwise leak because
         * ownership has not been handed to filter->runtime yet. */
        auto runtime = std::make_unique<PointPillarsRuntime>();
        runtime->load(filter->config, filter->device ? filter->device : DEFAULT_DEVICE, filter->nireq);

        G3DInferenceAsyncState *state = get_async_state(filter);
        state->flushing.store(false);
        state->last_flow.store(GST_FLOW_OK);

        GST_INFO_OBJECT(filter, "Loaded PointPillars runtime with config=%s device=%s nireq=%zu", filter->config,
                        filter->device ? filter->device : DEFAULT_DEVICE, runtime->concurrency());

        GMutexLockGuard lock(&filter->mutex);
        delete get_runtime(filter);
        filter->runtime = runtime.release();
        filter->initialized = TRUE;
        return TRUE;
    } catch (const std::exception &e) {
        GST_ELEMENT_ERROR(filter, LIBRARY, INIT, ("Failed to initialize PointPillars runtime"), ("%s", e.what()));
        GMutexLockGuard lock(&filter->mutex);
        delete get_runtime(filter);
        filter->runtime = NULL;
        filter->initialized = FALSE;
        return FALSE;
    }
}

static gboolean gst_g3d_inference_stop(GstBaseTransform *trans) {
    GstG3DInference *filter = GST_G3D_INFERENCE(trans);
    G3DInferenceAsyncState *state = get_async_state(filter);

    /* Stop the workers first: they hold raw pointers to this element and to the
     * queued buffers, so nothing may outlive this point. Setting the flushing
     * flag keeps a worker from blocking in gst_pad_push() while we join it. */
    if (state)
        state->flushing.store(true);

    if (PointPillarsRuntime *runtime = get_runtime(filter))
        runtime->shutdown();

    if (state) {
        for (const PendingFramePtr &frame : state->queue.take_all())
            discard_frame(frame);
    }

    GMutexLockGuard lock(&filter->mutex);
    delete get_runtime(filter);
    filter->runtime = NULL;
    filter->initialized = FALSE;
    return TRUE;
}

/* Never called: generate_output is overridden and consumes the queued buffer
 * itself. Kept registered because GstBaseTransform's internal logic checks for
 * a transform_ip implementation when deciding it can work in place. */
static GstFlowReturn gst_g3d_inference_transform_ip(GstBaseTransform *trans, GstBuffer *buffer) {
    (void)buffer;
    GST_LOG_OBJECT(trans, "transform_ip (unused, inference runs asynchronously)");
    return GST_BASE_TRANSFORM_FLOW_DROPPED;
}

static void gst_g3d_inference_process(GstG3DInference *filter, InferChain &chain, const PendingFramePtr &frame,
                                      LidarMeta *lidar_meta, float score_threshold) {
    G3DInferenceAsyncState *state = get_async_state(filter);
    PointPillarsRuntime *runtime = get_runtime(filter);

    if (state->flushing.load()) {
        frame->status = GST_FLOW_FLUSHING;
        frame->ready.store(true, std::memory_order_release);
        push_ready_frames(filter);
        state->end_frame();
        return;
    }

    try {
        const float *points = reinterpret_cast<const float *>(frame->map_info.data);
        std::vector<Detection> detections =
            runtime->infer(chain, points, lidar_meta->lidar_point_count, score_threshold);

        GstAnalyticsRelationMeta *rmeta = gst_buffer_get_analytics_relation_meta(frame->buffer);
        if (!rmeta)
            rmeta = gst_buffer_add_analytics_relation_meta(frame->buffer);
        if (!rmeta)
            throw std::runtime_error("Failed to allocate GstAnalyticsRelationMeta");

        const size_t detection_count = emit_3d_od_mtds(rmeta, detections);
        lidar_meta->exit_g3dinference_timestamp = get_exit_g3dinference_timestamp(filter);

        GST_DEBUG_OBJECT(
            filter, "Attached %zu PointPillars 3D detections for frame_id=%zu exit_g3dinference_ts=%" GST_TIME_FORMAT,
            detection_count, lidar_meta->frame_id, GST_TIME_ARGS(lidar_meta->exit_g3dinference_timestamp));
    } catch (const std::exception &e) {
        frame->status = GST_FLOW_ERROR;
        frame->error = e.what();
    }

    /* Release so the metadata written above is visible to the thread that
     * eventually pushes this buffer. */
    frame->ready.store(true, std::memory_order_release);
    push_ready_frames(filter);

    /* Decremented only after push_ready_frames() has returned, so that an
     * in-flight count of zero really means no worker is touching any frame. */
    state->end_frame();
}

static GstFlowReturn gst_g3d_inference_generate_output(GstBaseTransform *trans, GstBuffer **outbuf) {
    GstG3DInference *filter = GST_G3D_INFERENCE(trans);
    G3DInferenceAsyncState *state = get_async_state(filter);

    /* Inference completes asynchronously, so nothing is handed back to
     * GstBaseTransform here. Buffers are pushed from the worker threads. */
    *outbuf = NULL;

    GstBuffer *buffer = trans->queued_buf;
    trans->queued_buf = NULL;
    if (!buffer)
        return GST_BASE_TRANSFORM_FLOW_DROPPED;

    /* Report an error raised by a worker for an earlier frame, so a failing
     * stream still tears the pipeline down. */
    const GstFlowReturn last_flow = state->last_flow.load();
    if (last_flow != GST_FLOW_OK) {
        gst_buffer_unref(buffer);
        return last_flow;
    }

    auto frame = std::make_shared<PendingFrame>();
    float score_threshold = DEFAULT_SCORE_THRESHOLD;
    LidarMeta *lidar_meta = nullptr;

    try {
        GMutexLockGuard lock(&filter->mutex);
        score_threshold = filter->score_threshold;

        if (!filter->initialized || !get_runtime(filter))
            throw std::runtime_error("Runtime is not initialized");

        buffer = gst_buffer_make_writable(buffer);
        frame->buffer = buffer;

        lidar_meta = get_lidar_meta(buffer);
        if (!lidar_meta)
            throw std::runtime_error("LidarMeta is missing from input buffer");

        /* Validated on the streaming thread so malformed input fails the
         * pipeline synchronously, as it did before inference went async. The
         * mapping is kept alive until the worker has finished reading the
         * points; push_ready_frames() unmaps it. */
        if (!gst_buffer_map(buffer, &frame->map_info, GST_MAP_READ))
            throw std::runtime_error("Failed to map input buffer");
        frame->mapped = true;

        const gsize expected_size = static_cast<gsize>(lidar_meta->lidar_point_count) * POINT_SIZE * sizeof(float);
        if (frame->map_info.size != expected_size)
            throw std::runtime_error("Input payload size does not match LidarMeta point count");
    } catch (const std::exception &e) {
        GST_ELEMENT_ERROR(filter, STREAM, FAILED, ("Failed to process LiDAR buffer"), ("%s", e.what()));
        frame->unmap();
        if (frame->buffer)
            gst_buffer_unref(frame->buffer);
        else
            gst_buffer_unref(buffer);
        frame->buffer = nullptr;
        return GST_FLOW_ERROR;
    }

    /* Queue before submitting so the output order matches the input order even
     * if the worker finishes before this thread returns. */
    state->queue.push(frame);
    state->begin_frame();

    if (!get_runtime(filter)->submit([filter, frame, lidar_meta, score_threshold](InferChain &chain) {
            gst_g3d_inference_process(filter, chain, frame, lidar_meta, score_threshold);
        })) {
        /* Pool is shutting down. Complete the frame so the queue can drain. */
        frame->status = GST_FLOW_FLUSHING;
        frame->ready.store(true, std::memory_order_release);
        push_ready_frames(filter);
        state->end_frame();
        return GST_FLOW_FLUSHING;
    }

    return GST_BASE_TRANSFORM_FLOW_DROPPED;
}

static gboolean gst_g3d_inference_sink_event(GstBaseTransform *trans, GstEvent *event) {
    GstG3DInference *filter = GST_G3D_INFERENCE(trans);
    G3DInferenceAsyncState *state = get_async_state(filter);

    switch (GST_EVENT_TYPE(event)) {
    case GST_EVENT_FLUSH_START:
        /* Downstream is about to reject buffers; let workers drop their results
         * instead of pushing them. Also release the streaming thread if it is
         * blocked submitting into a full queue, otherwise it could never reach
         * FLUSH_STOP. This event is delivered on a different thread, so it can
         * run while the streaming thread is blocked. */
        state->flushing.store(true);
        {
            GMutexLockGuard lock(&filter->mutex);
            if (PointPillarsRuntime *runtime = get_runtime(filter))
                runtime->set_submit_unblocked(true);
        }
        break;
    case GST_EVENT_FLUSH_STOP:
        /* Wait only for workers to stop touching their frames -- results are
         * dropped during a flush, so waiting for them to be pushed would hang.
         * Then discard whatever is left so the new segment starts empty. */
        wait_for_in_flight(filter);
        for (const PendingFramePtr &frame : state->queue.take_all())
            discard_frame(frame);
        state->flushing.store(false);
        state->last_flow.store(GST_FLOW_OK);
        {
            GMutexLockGuard lock(&filter->mutex);
            if (PointPillarsRuntime *runtime = get_runtime(filter))
                runtime->set_submit_unblocked(false);
        }
        break;
    default:
        if (gst_event_type_get_flags(GST_EVENT_TYPE(event)) & GST_EVENT_TYPE_SERIALIZED)
            drain_pending(filter);
        break;
    }

    return GST_BASE_TRANSFORM_CLASS(gst_g3d_inference_parent_class)->sink_event(trans, event);
}

static GstCaps *gst_g3d_inference_transform_caps(GstBaseTransform *trans, GstPadDirection direction, GstCaps *caps,
                                                 GstCaps *filter_caps) {
    (void)trans;
    (void)direction;
    (void)caps;
    (void)filter_caps;

    return gst_caps_from_string("application/x-lidar");
}