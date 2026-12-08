#include "model.hpp"

namespace xc {
Checker::Checker(AnalysisOptions options)
    : Checker(std::make_unique<Impl>(std::make_shared<const AnalysisOptions>(std::move(options)))) {}

Checker::Checker(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Checker::~Checker() = default;
Checker::Checker(Checker&&) noexcept = default;
Checker& Checker::operator=(Checker&&) noexcept = default;

Checker Checker::makeUnit() const {
    auto unit = std::make_unique<Impl>(impl_->options_);
    unit->types_.sharePool(impl_->types_);
    return Checker(std::move(unit));
}

void Checker::index(CXTranslationUnit tu) {
    impl_->index(clang_getTranslationUnitCursor(tu));
}

void Checker::merge(Checker&& unit) {
    impl_->merge(std::move(*unit.impl_));
}

const std::set<Diagnostic>& Checker::run() {
    impl_->run();
    return impl_->diagnostics;
}
}
