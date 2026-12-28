#pragma once
// No submission/model execution: verify cache boundaries and ownership directly.
static void FinitePipelineTests(const std::shared_ptr<GpuProviderContext>& original) {
    Reject([&] { FiniteFields invalid(nullptr); });
    auto context = std::make_shared<GpuProviderContext>(original->Device(), original->Queue());
    std::weak_ptr<GpuProviderContext> weakContext = context;
    std::array<std::unique_ptr<FiniteFields>, 4> scans;
    std::array<std::exception_ptr, 4> errors{};
    // Exercise first-use races without sharing any per-scan mutable resources.
    std::vector<std::thread> threads;
    threads.reserve(scans.size());
    try {
        for (size_t i = 0; i < scans.size(); ++i) threads.emplace_back([&, i] {
            try { scans[i] = std::make_unique<FiniteFields>(context); }
            catch (...) { errors[i] = std::current_exception(); }
        });
    } catch (...) {
        for (auto& thread : threads) thread.join();
        throw;
    }
    for (auto& thread : threads) thread.join();
    for (const auto& error : errors) if (error) std::rethrow_exception(error);
    const auto weakPipeline = scans[0]->PipelineForTest();
    for (const auto& scan : scans)
        Require(scan->PipelineForTest().lock() == weakPipeline.lock(), "finite pipeline not reused");
    for (auto& scan : scans) scan.reset();
    Require(!weakPipeline.expired(), "finite pipeline lost between jobs");
    auto next = std::make_unique<FiniteFields>(context);
    Require(next->PipelineForTest().lock() == weakPipeline.lock(), "finite pipeline recreated");
    {
        FiniteFields other(original);
        Require(other.PipelineForTest().lock() != weakPipeline.lock(), "finite pipeline crossed contexts");
    }
    context.reset();
    Require(!weakContext.expired() && !weakPipeline.expired(), "scan lost provider/pipeline owner");
    next.reset();
    Require(weakContext.expired() && weakPipeline.expired(), "finite cache leaked context/pipeline");
    std::cout << "PASS finite_pipeline concurrent_scans=4 context_isolation=1 released=1 model_runs=0\n" << std::flush;
}