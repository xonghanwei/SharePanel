#pragma once

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sc::forward {

// The single verdict every rule returns. It describes how the chain must
// continue, independently of the concrete route carried by the decision.
enum class ForwardingVerdict {
    Pass,
    Resolve,
    Reject
};

inline const char* forwardingVerdictName(ForwardingVerdict verdict) {
    switch (verdict) {
    case ForwardingVerdict::Pass: return "Pass";
    case ForwardingVerdict::Resolve: return "Resolve";
    case ForwardingVerdict::Reject: return "Reject";
    }
    return "Unknown";
}

// Where a message has to go after the whole chain has been evaluated.
// Reject is the final chain result; rules express rejection through
// ForwardingVerdict::Reject instead.
enum class ForwardingAction {
    None,
    LocalDeliver,
    UplinkForward,
    Reject
};

inline const char* forwardingActionName(ForwardingAction action) {
    switch (action) {
    case ForwardingAction::None: return "None";
    case ForwardingAction::LocalDeliver: return "LocalDeliver";
    case ForwardingAction::UplinkForward: return "UplinkForward";
    case ForwardingAction::Reject: return "Reject";
    }
    return "Unknown";
}

// Immutable context of the connection that produced the message.
struct ForwardingContext {
    std::uint32_t groupId = 0;
    std::string senderGuid;
    std::uint32_t senderRoleId = 0;
    std::string senderRoleName;
};

// What the caller wants to reach. Clients normally only know targetGuid;
// targetGroupId is used by server-side callers that already resolved a group.
struct ForwardingRequest {
    std::string targetGuid;
    std::uint32_t targetGroupId = 0;
};

// A locally known target. The resolver is a rule dependency, not a database
// dependency, so rules stay testable and reusable by the upper and the middle
// server.
struct ForwardingCandidate {
    std::string guid;
    std::uint32_t groupId = 0;
    std::uint64_t connectionId = 0;
    bool online = true;
    std::uint32_t roleId = 0;
    std::string roleName;
};

struct ForwardingDecision {
    ForwardingAction action = ForwardingAction::None;
    std::string targetGuid;
    std::uint32_t groupId = 0;
    std::uint64_t targetConnectionId = 0;
    std::string error;
};

// The only result format accepted from a rule. Use the factories so that a
// verdict and its decision can never disagree.
struct ForwardingRuleResult {
    ForwardingVerdict verdict = ForwardingVerdict::Pass;
    ForwardingDecision decision;

    static ForwardingRuleResult pass() {
        return {};
    }

    static ForwardingRuleResult resolve(ForwardingDecision decision) {
        if (decision.action != ForwardingAction::LocalDeliver &&
            decision.action != ForwardingAction::UplinkForward) {
            return reject(decision.error.empty()
                              ? "resolve requires a route action"
                              : decision.error);
        }
        decision.error.clear();
        return ForwardingRuleResult{ForwardingVerdict::Resolve,
                                    std::move(decision)};
    }

    static ForwardingRuleResult reject(std::string error) {
        ForwardingDecision decision;
        decision.action = ForwardingAction::Reject;
        decision.error = std::move(error);
        return ForwardingRuleResult{ForwardingVerdict::Reject,
                                    std::move(decision)};
    }
};

// A rule decides whether it applies and, when it does, where the message goes.
// Every implementation returns the same ForwardingRuleResult format.
class IForwardingRule {
public:
    virtual ~IForwardingRule() = default;
    virtual const char* name() const = 0;
    virtual ForwardingRuleResult evaluate(const ForwardingContext& context,
                                          const ForwardingRequest& request) const = 0;
};

// An ordered chain of rules. Every enabled rule is evaluated in insertion
// order: Pass continues the chain without producing a route, Resolve records a
// route and lets later rules override it, and Reject rejects the whole chain.
class ForwardingRuleSet final {
public:
    struct RuleEntry {
        std::unique_ptr<IForwardingRule> rule;
        bool enabled = true;
    };

    // Returns the zero-based index of the added rule.
    std::size_t add(std::unique_ptr<IForwardingRule> rule) {
        if (!rule) {
            return rules_.size();
        }
        rules_.push_back(RuleEntry{std::move(rule), true});
        return rules_.size() - 1;
    }

    std::size_t size() const { return rules_.size(); }

    const char* name(std::size_t index) const {
        return index < rules_.size() && rules_[index].rule
                   ? rules_[index].rule->name()
                   : "";
    }

    bool enabled(std::size_t index) const {
        return index < rules_.size() && rules_[index].enabled;
    }

    void setEnabled(std::size_t index, bool value) {
        if (index < rules_.size()) {
            rules_[index].enabled = value;
        }
    }

    // Enables exactly the given indexes and disables all others. Indexes are
    // evaluated in insertion order regardless of the order passed here.
    void select(std::initializer_list<std::size_t> indexes) {
        for (auto& entry : rules_) {
            entry.enabled = false;
        }
        for (const std::size_t index : indexes) {
            setEnabled(index, true);
        }
    }

    void select(const std::vector<std::size_t>& indexes) {
        for (auto& entry : rules_) {
            entry.enabled = false;
        }
        for (const std::size_t index : indexes) {
            setEnabled(index, true);
        }
    }

    void selectAll() {
        for (auto& entry : rules_) {
            entry.enabled = true;
        }
    }

    ForwardingDecision decide(const ForwardingContext& context,
                              const ForwardingRequest& request) const {
        ForwardingDecision result;
        bool producedRoute = false;
        for (const auto& entry : rules_) {
            if (!entry.enabled || !entry.rule) {
                continue;
            }
            const ForwardingRuleResult step = entry.rule->evaluate(context, request);
            switch (step.verdict) {
            case ForwardingVerdict::Pass:
                continue;
            case ForwardingVerdict::Resolve:
                result = step.decision;
                producedRoute = true;
                break;
            case ForwardingVerdict::Reject:
                return ForwardingRuleResult::reject(
                           step.decision.error.empty()
                               ? "forwarding rule rejected"
                               : step.decision.error)
                    .decision;
            }
        }
        if (!producedRoute) {
            return ForwardingRuleResult::reject(
                       "no forwarding rule produced a route")
                .decision;
        }
        return result;
    }

private:
    std::vector<RuleEntry> rules_;
};

// The first concrete rule: preserve the existing behaviour, where a message is
// delivered to a target guid inside the current group and is handed to the
// upper server when the target is not known locally.
class GuidGroupForwardingRule final : public IForwardingRule {
public:
    using CandidateResolver =
        std::function<bool(const std::string&, ForwardingCandidate*)>;

    explicit GuidGroupForwardingRule(CandidateResolver resolver)
        : resolver_(std::move(resolver)) {}

    const char* name() const override { return "guid_group"; }

    ForwardingRuleResult evaluate(const ForwardingContext& context,
                                  const ForwardingRequest& request) const override {
        if (request.targetGuid.empty()) {
            return ForwardingRuleResult::reject("target guid must not be empty");
        }

        auto uplink = [&request](std::uint32_t groupId) {
            ForwardingDecision decision;
            decision.action = ForwardingAction::UplinkForward;
            decision.targetGuid = request.targetGuid;
            decision.groupId = groupId;
            return ForwardingRuleResult::resolve(std::move(decision));
        };

        if (request.targetGroupId != 0 &&
            request.targetGroupId != context.groupId) {
            return uplink(request.targetGroupId);
        }

        ForwardingCandidate candidate;
        if (resolver_ && resolver_(request.targetGuid, &candidate)) {
            if (candidate.groupId != context.groupId) {
                return uplink(candidate.groupId);
            }
            if (!candidate.online) {
                return ForwardingRuleResult::reject("target client is offline");
            }

            ForwardingDecision decision;
            decision.action = ForwardingAction::LocalDeliver;
            decision.targetGuid = request.targetGuid;
            decision.groupId = context.groupId;
            return ForwardingRuleResult::resolve(std::move(decision));
        }

        // An unknown guid may belong to another group; the upper server is
        // the only component allowed to resolve that mapping.
        return uplink(context.groupId);
    }

private:
    CandidateResolver resolver_;
};

// Upper-server rule: resolve a target group to the group server connection
// registered for it. The upper server is the only component that owns the
// group -> group server table.
class GroupForwardingRule final : public IForwardingRule {
public:
    using GroupResolver =
        std::function<bool(std::uint32_t, ForwardingCandidate*)>;

    explicit GroupForwardingRule(GroupResolver resolver)
        : resolver_(std::move(resolver)) {}

    const char* name() const override { return "group"; }

    ForwardingRuleResult evaluate(const ForwardingContext& context,
                                  const ForwardingRequest& request) const override {
        if (request.targetGroupId == 0) {
            return ForwardingRuleResult::reject("target group id is required");
        }
        if (context.groupId != 0 && request.targetGroupId == context.groupId) {
            return ForwardingRuleResult::reject(
                "target group must differ from source group");
        }

        ForwardingCandidate candidate;
        if (!resolver_ || !resolver_(request.targetGroupId, &candidate) ||
            candidate.groupId != request.targetGroupId ||
            candidate.connectionId == 0 || !candidate.online) {
            return ForwardingRuleResult::reject(
                "target group server is not available");
        }

        ForwardingDecision decision;
        decision.action = ForwardingAction::LocalDeliver;
        decision.targetGuid = request.targetGuid;
        decision.groupId = request.targetGroupId;
        decision.targetConnectionId = candidate.connectionId;
        return ForwardingRuleResult::resolve(std::move(decision));
    }

private:
    GroupResolver resolver_;
};

// Condition-only rule used in chains: it passes the message on when the
// sender/target roles are allowed and rejects it otherwise. It never produces
// a terminal route, so earlier route rules stay in effect.
class RoleForwardingRule final : public IForwardingRule {
public:
    using RoleResolver =
        std::function<bool(const std::string&, ForwardingCandidate*)>;

    RoleForwardingRule(std::vector<std::uint32_t> senderRoleIds,
                       std::vector<std::uint32_t> targetRoleIds,
                       RoleResolver resolver)
        : senderRoleIds_(senderRoleIds.begin(), senderRoleIds.end()),
          targetRoleIds_(targetRoleIds.begin(), targetRoleIds.end()),
          resolver_(std::move(resolver)) {}

    const char* name() const override { return "role"; }

    ForwardingRuleResult evaluate(const ForwardingContext& context,
                                  const ForwardingRequest& request) const override {
        if (!senderRoleIds_.empty() &&
            senderRoleIds_.find(context.senderRoleId) == senderRoleIds_.end()) {
            return ForwardingRuleResult::reject("sender role is not allowed");
        }
        if (!targetRoleIds_.empty()) {
            ForwardingCandidate candidate;
            if (!resolver_ || !resolver_(request.targetGuid, &candidate) ||
                targetRoleIds_.find(candidate.roleId) == targetRoleIds_.end()) {
                return ForwardingRuleResult::reject("target role is not allowed");
            }
        }
        return ForwardingRuleResult::pass();
    }

private:
    std::unordered_set<std::uint32_t> senderRoleIds_;
    std::unordered_set<std::uint32_t> targetRoleIds_;
    RoleResolver resolver_;
};

} // namespace sc::forward
