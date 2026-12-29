#include "LICM.hpp"

#include "Constant.hpp"
#include "GlobalVariable.hpp"
#include <vector>

#include "BasicBlock.hpp"
#include "Function.hpp"
#include "Instruction.hpp"
#include "PassManager.hpp"

/**
 * @brief 循环不变式外提Pass的主入口函数
 * 
 */
void LoopInvariantCodeMotion::run()
{
    func_info_ = new FuncInfo(m_);
    func_info_->run();
    for (auto func : m_->get_functions())
    {
        if (func->is_declaration()) continue;
        loop_detection_ = new LoopDetection(func);
        loop_detection_->run();
        for (auto loop : loop_detection_->get_loops())
        {
            // 遍历处理顶层循环
            if (loop->get_parent() == nullptr) traverse_loop(loop);
        }
        delete loop_detection_;
        loop_detection_ = nullptr;
    }
    delete func_info_;
    func_info_ = nullptr;
}

/**
 * @brief 遍历循环及其子循环
 * @param loop 当前要处理的循环
 * 
 */
void LoopInvariantCodeMotion::traverse_loop(Loop* loop)
{
    // 先外层再内层，这样不用在插入 preheader 后更改循环
    run_on_loop(loop);
    for (auto sub_loop : loop->get_sub_loops())
    {
        traverse_loop(sub_loop);
    }
}

std::unordered_set<Value*> LoopInvariantCodeMotion::collect_loop_store_vars(Loop* loop)
{
    std::unordered_set<Value*> written;
    for (auto bb : loop->get_blocks()) {
        for (auto inst : bb->get_instructions()) {
            if (auto store = dynamic_cast<StoreInst*>(inst))
                written.insert(FuncInfo::store_ptr(store));
            if (auto call = dynamic_cast<CallInst*>(inst)) {
                auto indirect = func_info_->get_stores(call);
                written.insert(indirect.begin(), indirect.end());
            }
        }
    }
    return written;
}

std::vector<Instruction*> LoopInvariantCodeMotion::collect_insts(Loop* loop)
{
    std::vector<Instruction*> result;
    for (auto bb : loop->get_blocks()) {
        auto &list = bb->get_instructions();
        result.insert(result.end(), list.begin(), list.end());
    }
    return result;
}

namespace {
// Array arguments can alias one another or a global array, but not a
// distinct allocation in this stack frame.
bool may_change(Value *base, const std::unordered_set<Value*> &writes)
{
    if (writes.count(base)) return true;
    if (dynamic_cast<AllocaInst*>(base)) return false;
    for (auto other : writes) {
        if (dynamic_cast<AllocaInst*>(other)) continue;
        if (dynamic_cast<Argument*>(base) || dynamic_cast<Argument*>(other))
            return true;
    }
    return false;
}

bool safe_address(Value *ptr)
{
    if (dynamic_cast<GlobalVariable*>(ptr) || dynamic_cast<AllocaInst*>(ptr))
        return true;
    auto gep = dynamic_cast<GetElementPtrInst*>(ptr);
    if (!gep || gep->get_num_operand() != 3) return false;
    auto base = gep->get_operand(0);
    auto zero = dynamic_cast<ConstantInt*>(gep->get_operand(1));
    auto index = dynamic_cast<ConstantInt*>(gep->get_operand(2));
    auto type = dynamic_cast<ArrayType*>(base->get_type()->get_pointer_element_type());
    return type && zero && zero->get_value() == 0 && index && index->get_value() >= 0 &&
           static_cast<unsigned>(index->get_value()) < type->get_num_of_elements() &&
           safe_address(base);
}

// A loop may run zero times. Only speculate operations whose safety
// does not depend on the branch that originally guarded them.
bool safe_operation(Instruction *inst)
{
    if (inst->is_div()) {
        auto divisor = dynamic_cast<ConstantInt*>(inst->get_operand(1));
        return divisor && divisor->get_value() != 0 && divisor->get_value() != -1;
    }
    if (inst->is_fdiv()) {
        auto divisor = dynamic_cast<ConstantFP*>(inst->get_operand(1));
        return divisor && divisor->get_value() != 0;
    }
    if (inst->is_load()) return safe_address(inst->get_operand(0));
    return inst->is_add() || inst->is_sub() || inst->is_mul() ||
           inst->is_fadd() || inst->is_fsub() || inst->is_fmul() ||
           inst->is_cmp() || inst->is_fcmp() || inst->is_gep() ||
           inst->is_zext() || inst->is_si2fp() || inst->is_fp2si();
}

bool safe_call(CallInst *call, FuncInfo &info, const std::unordered_set<Value*> &writes)
{
    auto callee = call->get_operand(0)->as<Function>();
    if (info.use_io(callee) || !info.get_stores(call).empty()) return false;
    for (auto read : info.get_loads(call))
        if (may_change(read, writes)) return false;

    // Purity alone does not guarantee termination or absence of traps.
    if (callee->get_basic_blocks().size() != 1) return false;
    for (auto inst : callee->get_entry_block()->get_instructions())
        if (!inst->is_ret() && !safe_operation(inst)) return false;
    return true;
}
}

void LoopInvariantCodeMotion::run_on_loop(Loop* loop)
{
    auto header = loop->get_header();
    auto &blocks = loop->get_blocks();
    std::unordered_set<BasicBlock*> inside(blocks.begin(), blocks.end());
    std::vector<BasicBlock*> outside;
    for (auto pred : header->get_pre_basic_blocks())
        if (!inside.count(pred)) outside.push_back(pred);
    if (outside.empty()) return;

    auto writes = collect_loop_store_vars(loop);
    auto instructions = collect_insts(loop);
    std::unordered_set<Value*> pending(instructions.begin(), instructions.end());
    std::vector<Instruction*> ordered;
    bool changed;
    do {
        changed = false;
        for (auto inst : instructions) {
            if (!pending.count(inst)) continue;
            bool ready = true;
            for (auto operand : inst->get_operands())
                if (pending.count(operand)) {
                    ready = false;
                    break;
                }
            if (!ready) continue;
            if (auto call = dynamic_cast<CallInst*>(inst)) {
                if (!safe_call(call, *func_info_, writes)) continue;
            } else {
                if (!safe_operation(inst)) continue;
                if (auto load = dynamic_cast<LoadInst*>(inst))
                    if (may_change(FuncInfo::load_ptr(load), writes)) continue;
            }
            pending.erase(inst);
            ordered.push_back(inst);
            changed = true;
        }
    } while (changed);
    if (ordered.empty()) return;

    auto pre = outside.front();
    if (outside.size() != 1 || pre->get_succ_basic_blocks().size() != 1) {
        pre = BasicBlock::create(m_, "", header->get_parent());
        for (auto inst : header->get_instructions()) {
            auto phi = dynamic_cast<PhiInst*>(inst);
            if (!phi) continue;
            auto pairs = phi->get_phi_pairs();
            phi->remove_all_operands();
            auto merge = outside.size() > 1 ? PhiInst::create_phi(phi->get_type(), pre) : nullptr;
            for (auto [value, pred] : pairs) {
                if (inside.count(pred)) phi->add_phi_pair_operand(value, pred);
                else if (merge) merge->add_phi_pair_operand(value, pred);
                else phi->add_phi_pair_operand(value, pre);
            }
            if (merge) phi->add_phi_pair_operand(merge, pre);
        }
        for (auto pred : outside)
            pred->get_terminator()->as<BranchInst>()->replace_all_bb_match(header, pre);
        BranchInst::create_br(header, pre);
        for (auto parent = loop->get_parent(); parent; parent = parent->get_parent())
            parent->add_block(pre);
    }
    loop->set_preheader(pre);
    for (auto inst : ordered) {
        inst->get_parent()->remove_instr(inst);
        inst->set_parent(pre);
        pre->add_instr_before_terminator(inst);
    }
}
