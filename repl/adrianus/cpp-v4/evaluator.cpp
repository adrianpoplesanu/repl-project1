#include "evaluator.h"
#include "utils.h"
#include "hashpair.cpp" // nu-mi place importul asta, as fi preferat sa import doar headerul
#include "builtins.cpp"
#include "gc.cpp"
#include "eval_utils.cpp"
#include "socket_utils.h"
#include "thread_utils.h"
#include "stack_thread.h"

#include <future>

static thread_local bool g_ad_apply_function_disable_async = false;
static thread_local bool g_ad_apply_method_disable_async = false;
static thread_local Evaluator* g_tls_evaluator = nullptr;

struct AdTaskEvalState {
    std::shared_ptr<GarbageCollector> gc;
    Ad_AST_Program* prog{nullptr};
    std::shared_ptr<TaskScheduler> sched;
};

static std::shared_ptr<GarbageCollector> make_task_gc() {
    return std::shared_ptr<GarbageCollector>(new GarbageCollector(), [](GarbageCollector* gc) {
        if (gc == nullptr) {
            return;
        }
        gc->forceFreeObjects();
        delete gc;
    });
}

static std::shared_ptr<AdTaskEvalState> make_task_eval_state(Evaluator* owner) {
    auto state = std::make_shared<AdTaskEvalState>();
    state->gc = make_task_gc();
    state->prog = owner->eval_program_root_;
    state->sched = owner->task_scheduler_;
    return state;
}

//Ad_Null_Object NULLOBJECT;
Ad_Boolean_Object TRUE(true);
Ad_Boolean_Object FALSE(false);

Ad_Object* Evaluator::Eval(Ad_AST_Node* node, Environment &env) {
    switch(node->type) {
        case ST_PROGRAM: {
            return EvalProgram(node, env);
        }
        break;
        case ST_LET_STATEMENT: {
            Ad_AST_LetStatement* let_stmt = (Ad_AST_LetStatement*)node;
            Ad_Object* obj = NULL;
            try {
                obj = Eval(let_stmt->value, env);
            } catch (AdSuspendRequest& sr) {
                auto prev = std::move(sr.resume_cont);
                Environment* env_c = &env;
                std::string name = let_stmt->name.value;
                sr.resume_cont = [prev = std::move(prev), env_c, name](Ad_Object* rv) {
                    Ad_Object* val = prev ? prev(rv) : rv;
                    env_c->setLocalParam(name, val);
                    return static_cast<Ad_Object*>(NULL);
                };
                throw;
            }
            env.setLocalParam(let_stmt->name.value, obj);
            return NULL;
        }
        break;
        case ST_ASSIGN_STATEMENT: {
            return EvalAssignStatement(node, env);
        }
        break;
        case ST_RETURN_STATEMENT: {
            Ad_AST_ReturnStatement* ret = (Ad_AST_ReturnStatement*)node;
            Ad_Object* val = NULL;
            if (ret->value != nullptr) {
                try {
                    val = Eval(ret->value, env);
                } catch (AdSuspendRequest& sr) {
                    sr.done_after = true;
                    throw;
                }
            }
            Ad_ReturnValue_Object* obj = new Ad_ReturnValue_Object();
            garbageCollector->addObject(obj);
            obj->value = val;
            return obj;
        }
        break;
        case ST_EXPRESSION_STATEMENT: {
            if (((Ad_AST_ExpressionStatement*)node)->expression) {
                return Eval(((Ad_AST_ExpressionStatement*)node)->expression, env);
            }
        }
        break;
        case ST_IDENTIFIER: {
            return EvalIdentifier(node, env);
        }
        break;
        case ST_INTEGER: {
            return ad_make_integer(garbageCollector, ((Ad_AST_Integer*)node)->value);
        }
        break;
        case ST_FLOAT: {
            return EvalFloatExpression(node, env);
        }
        break;
        case ST_BOOLEAN: {
            return NativeBoolToBooleanObject(((Ad_AST_Boolean*)node)->value);
        }
        break;
        case ST_INFIX_EXPRESSION: {
            Ad_AST_InfixExpression* inf = (Ad_AST_InfixExpression*)node;
            Ad_Object* left = NULL;
            try {
                left = Eval(inf->left, env);
            } catch (AdSuspendRequest& sr) {
                auto prev = std::move(sr.resume_cont);
                Ad_AST_Node* right_expr = inf->right;
                AdInfixOp op = inf->op;
                Environment* env_c = &env;
                sr.resume_cont = [prev = std::move(prev), right_expr, op, env_c](Ad_Object* rv) {
                    Evaluator* ev = g_tls_evaluator;
                    Ad_Object* left_v = prev ? prev(rv) : rv;
                    try {
                        Ad_Object* right_v = ev->Eval(right_expr, *env_c);
                        return ev->EvalInfixExpression(op, left_v, right_v);
                    } catch (AdSuspendRequest& sr2) {
                        auto prev2 = std::move(sr2.resume_cont);
                        Ad_Object* left_c = left_v;
                        AdInfixOp op_c = op;
                        sr2.resume_cont = [prev2 = std::move(prev2), left_c, op_c](Ad_Object* rv2) {
                            Evaluator* ev2 = g_tls_evaluator;
                            Ad_Object* right_v = prev2 ? prev2(rv2) : rv2;
                            return ev2->EvalInfixExpression(op_c, left_c, right_v);
                        };
                        throw;
                    }
                };
                throw;
            }
            Ad_Object* right = NULL;
            try {
                right = Eval(inf->right, env);
            } catch (AdSuspendRequest& sr) {
                auto prev = std::move(sr.resume_cont);
                Ad_Object* left_c = left;
                AdInfixOp op = inf->op;
                sr.resume_cont = [prev = std::move(prev), left_c, op](Ad_Object* rv) {
                    Evaluator* ev = g_tls_evaluator;
                    Ad_Object* right_v = prev ? prev(rv) : rv;
                    return ev->EvalInfixExpression(op, left_c, right_v);
                };
                throw;
            }
            return EvalInfixExpression(inf->op, left, right);
        }
        break;
        case ST_PREFIX_EXPRESSION: {
            Ad_Object* right = Eval(((Ad_AST_PrefixExpression*)node)->right, env);
            return EvalPrefixExpression(((Ad_AST_PrefixExpression*)node)->_operator, right);
        }
        break;
        case ST_IF_EXPRESSION: {
            return EvalIfExpression(node, env);
        }
        break;
        case ST_BLOCK_STATEMENT: {
            Ad_Object* result = EvalBlockStatement(node, env);
            //GarbageCollectEnvironments(); // after a block statement eval is ended it's NOT safe to garbage collect the environment, a nested while/if would trigger an unwanted garbage collect
            return result;
        }
        break;
        case ST_FUNCTION_LITERAL: {
            Ad_Function_Object* obj = new Ad_Function_Object(((Ad_AST_FunctionLiteral*)node)->parameters, ((Ad_AST_FunctionLiteral*)node)->default_params, ((Ad_AST_FunctionLiteral*)node)->body, &env);
            obj->is_async = ((Ad_AST_FunctionLiteral*)node)->is_async;
            garbageCollector->addObject(obj);
            // TODP: add obj to gc
            return obj;
        }
        break;
        case ST_CALL_EXPRESSION: {
            return evalCallExpression(node, &env);
        }
        break;
        case ST_SPAWN_EXPRESSION: {
            Ad_AST_SpawnExpression* sp = (Ad_AST_SpawnExpression*)node;
            Ad_Object* callee = Eval(sp->function, env);
            if (IsError(callee)) {
                return callee;
            }
            std::vector<Ad_Object*> spawn_args;
            for (size_t i = 0; i < sp->arguments.size(); i++) {
                Ad_Object* a = Eval(sp->arguments[i], env);
                if (IsError(a)) {
                    return a;
                }
                spawn_args.push_back(a);
            }
            return spawnCall(callee, spawn_args, &env);
        }
        break;
        case ST_AWAIT_EXPRESSION: {
            Ad_AST_AwaitExpression* aw = (Ad_AST_AwaitExpression*)node;
            Ad_Object* inner = Eval(aw->operand, env);
            if (IsError(inner)) {
                return inner;
            }
            if (inner->type != OBJ_TASK) {
                Ad_Error_Object* err = new Ad_Error_Object("await requires a task (spawn result)");
                garbageCollector->addObject(err);
                return err;
            }
            Ad_Task_Object* task_obj = (Ad_Task_Object*)inner;
            try {
                return ad_task_join_handle(task_obj->handle, garbageCollector);
            } catch (const std::exception& ex) {
                Ad_Error_Object* err = new Ad_Error_Object(std::string("await/join error: ") + ex.what());
                garbageCollector->addObject(err);
                return err;
            }
        }
        break;
        case ST_WHILE_EXPRESSION: {
            return EvalWhileExpression(node, env);
        }
        break;
        case ST_STRING_LITERAL: {
            return EvalString(node, env);
        }
        break;
        case ST_LIST_LITERAL: {
            std::vector<Ad_Object*> elements = EvalExpressions(((Ad_AST_ListLiteral*)node)->elements, env);
            Ad_List_Object* obj = new Ad_List_Object(elements);
            //std::cout << "adding a list to gc\n";
            garbageCollector->addObject(obj);
            return obj;
        }
        break;
        case ST_INDEX_EXPRESSION: {
            return evalIndexExpression(node, &env);
        }
        break;
        case ST_HASH_LITERAL: {
            return EvalHashLiteral(node, env);
        }
        break;
        case ST_DEF_STATEMENT: {
            return EvalDefStatement(node, env);
        }
        break;
        case ST_COMMENT: {
            // this is just a comment, do nothing in the evaluator
            return NULL;
        }
        break;
        case ST_CLASS_STATEMENT: {
            return EvalClassStatement(node, env);
        }
        break;
        case ST_MEMBER_ACCESS: {
            return EvalMemberAccess(node, env);
        }
        break;
        case ST_PREFIX_INCREMENT: {
            return EvalPrefixIncrement(node, env);
        }
        break;
        case ST_POSTFIX_INCREMENT: {
            return EvalPostfixIncrement(node, env);
        }
        break;
        case ST_FOR_EXPRESSION: {
            return EvalForExpression(node, env);
        }
        break;
        case ST_BREAK_STATEMENT: {
            return EvalBreakStatement(node, env);
        }
        break;
        case ST_CONTINUE_STATEMENT: {
            return EvalContinueStatement(node, env);
        }
        break;
        case ST_NULL_EXPRESSION: {
            return EvalNullExpression(node, env);
        }
        break;
        case ST_THIS_EXPRESSION: {
            return evalThisExpression(node, &env);
        }
        break;
        case ST_PLUS_EQUALS: {
            return evalPlusEqualsStatement(node, &env);
        }
        break;
        default:
            std::cout << "unimplemented eval for token " << statement_type_map[node->type] << "\n";
        break;
    }
    return NULL;
}

Ad_Object* Evaluator::EvalProgram(Ad_AST_Node* node, Environment &env) {
    // for the next if to work include utils.cpp and comment out the test_parser.cpp import in main.cpp and the code references from main.cpp
    //if (node) {
    //    print_ast_nodes(node, 0);
    //}
    if (node != nullptr && node->type == ST_PROGRAM) {
        eval_program_root_ = (Ad_AST_Program*)node;
    }
    Init();
    Ad_Object* result;
    for (std::vector<Ad_AST_Node*>::iterator it = ((Ad_AST_Program*)node)->statements.begin() ; it != ((Ad_AST_Program*)node)->statements.end(); ++it) {
        result = NULL;
        Ad_AST_Node *obj = *it;
        result = Eval(obj, env);
        if (result != NULL) {
            //result->Print();
            if (result->Type() != OBJ_SIGNAL) {
                // no need to print signal objects
                std::cout << result->Inspect();
                std::cout << "\n";
                //std::cout << "object to be deleted: " << result->type << "\n";
            }
        }
        if (result != NULL && result->Type() == OBJ_SIGNAL) return result; // exit() builtin was used in order to trigger the stopping of the process
        if (result != NULL && result->Type() == OBJ_ERROR) {
            if (garbageCollector->collectionDue()) {
                garbageCollector->markObjects();
                garbageCollector->sweepObjects();
                garbageCollector->noteCollected();
            }
            return NULL;
        }
        if (garbageCollector->collectionDue()) {
            GarbageCollectEnvironments();
            garbageCollector->markObjects();
            garbageCollector->sweepObjects();
            garbageCollector->noteCollected();
        }
    }
    return NULL;
}

void Evaluator::Init() {
    NULLOBJECT.permanent = true;
    TRUE.permanent = true;
    FALSE.permanent = true;
}

void Evaluator::GarbageCollectEnvironments() {
    //std::cout << "cleaning up environments\n";
    garbageCollector->sweepEnvironments();
}

Ad_Object* Evaluator::EvalInfixExpression(AdInfixOp op, Ad_Object* left, Ad_Object* right) {
    if (left == NULL || right == NULL) {
        return NULL;
    }
    const Ad_Object_Type left_type = left->type;
    const Ad_Object_Type right_type = right->type;
    if (left_type == OBJ_ERROR) {
        Ad_Error_Object* error_obj = (Ad_Error_Object*) left;
        Ad_Error_Object *obj = new Ad_Error_Object(error_obj->message);
        garbageCollector->addObject(obj);
        return obj;
    }
    if (right_type == OBJ_ERROR) {
        Ad_Error_Object* error_obj = (Ad_Error_Object*) right;
        Ad_Error_Object *obj = new Ad_Error_Object(error_obj->message);
        garbageCollector->addObject(obj);
        return obj;
    }
    if (left_type == OBJ_NULL || right_type == OBJ_NULL) {
        return EvalNullInfixExpression(op, left, right);
    }
    if (left_type == OBJ_INT && right_type == OBJ_INT) {
        return EvalIntegerInfixExpression(op, left, right);
    }
    if (left_type == OBJ_BOOL && right_type == OBJ_BOOL) {
        return EvalBooleanInfixExpression(op, left, right);
    }
    if (left_type == OBJ_STRING && right_type == OBJ_STRING) {
        return EvalStringInfixExpression(op, left, right);
    }
    if (left_type == OBJ_STRING && right_type == OBJ_INT) {
        return EvalStringAndIntInfixExpression(op, left, right);
    }
    if (left_type == OBJ_INT && right_type == OBJ_STRING) {
        return EvalIntAndStringInfixExpression(op, left, right);
    }
    if (left_type == OBJ_FLOAT && right_type == OBJ_FLOAT) {
        return EvalFloatInfixExpression(op, left, right);
    }
    if (left_type == OBJ_HASH && right_type == OBJ_HASH) {
        return EvalHashInfixExpression(op, left, right);
    }
    std::cout << "[ INTERNAL] eval infix expression will return NULL: " << left->Inspect() << " op=" << static_cast<int>(op) << " " << right->Inspect() << "\n";
    return NULL;
}

Ad_Object* Evaluator::EvalIntegerInfixExpression(AdInfixOp op, Ad_Object* left, Ad_Object* right) {
    if (left == NULL || right == NULL) {
        std::cout << "nu exista in env variabilele astea\n";
        return NULL;
    }
    int left_val = ((Ad_Integer_Object*)left)->value;
    int right_val = ((Ad_Integer_Object*)right)->value;
    switch (op) {
        case AdInfixOp::Add:
            return ad_make_integer(garbageCollector, left_val + right_val);
        case AdInfixOp::Sub:
            return ad_make_integer(garbageCollector, left_val - right_val);
        case AdInfixOp::Mul:
            return ad_make_integer(garbageCollector, left_val * right_val);
        case AdInfixOp::Div:
            return ad_make_integer(garbageCollector, left_val / right_val);
        case AdInfixOp::Mod:
            return ad_make_integer(garbageCollector, left_val % right_val);
        case AdInfixOp::Lt:
            return NativeBoolToBooleanObject(left_val < right_val);
        case AdInfixOp::Gt:
            return NativeBoolToBooleanObject(left_val > right_val);
        case AdInfixOp::Lte:
            return NativeBoolToBooleanObject(left_val <= right_val);
        case AdInfixOp::Gte:
            return NativeBoolToBooleanObject(left_val >= right_val);
        case AdInfixOp::Eq:
            return NativeBoolToBooleanObject(left_val == right_val);
        case AdInfixOp::Ne:
            return NativeBoolToBooleanObject(left_val != right_val);
        default:
            return NULL;
    }
}

Ad_Object* Evaluator::EvalBooleanInfixExpression(AdInfixOp op, Ad_Object* left, Ad_Object* right) {
    bool left_val = ((Ad_Boolean_Object*)left)->value;
    bool right_val = ((Ad_Boolean_Object*)right)->value;
    switch (op) {
        case AdInfixOp::Eq:
            return NativeBoolToBooleanObject(left_val == right_val);
        case AdInfixOp::Ne:
            return NativeBoolToBooleanObject(left_val != right_val);
        case AdInfixOp::And:
        case AdInfixOp::AndAnd:
            return NativeBoolToBooleanObject(left_val && right_val);
        case AdInfixOp::Or:
        case AdInfixOp::OrOr:
            return NativeBoolToBooleanObject(left_val || right_val);
        default:
            return NULL;
    }
}

Ad_Object* Evaluator::EvalStringInfixExpression(AdInfixOp op, Ad_Object* left, Ad_Object* right) {
    std::string left_val = ((Ad_String_Object*)left)->value;
    std::string right_val = ((Ad_String_Object*)right)->value;
    switch (op) {
        case AdInfixOp::Add: {
            Ad_String_Object* obj = new Ad_String_Object(left_val + right_val);
            garbageCollector->addObject(obj);
            return obj;
        }
        case AdInfixOp::Sub: {
            size_t pos = left_val.find(right_val);
            if (pos != std::string::npos) {
                left_val.erase(pos, right_val.size());
            }
            Ad_String_Object* obj = new Ad_String_Object(left_val);
            garbageCollector->addObject(obj);
            return obj;
        }
        case AdInfixOp::Eq:
            return NativeBoolToBooleanObject(left_val == right_val);
        case AdInfixOp::Ne:
            return NativeBoolToBooleanObject(left_val != right_val);
        default:
            return NULL;
    }
}

Ad_Object* Evaluator::EvalStringAndIntInfixExpression(AdInfixOp op, Ad_Object* left, Ad_Object* right) {
    if (op != AdInfixOp::Add) {
        return NULL;
    }
    std::string left_val = ((Ad_String_Object*)left)->value;
    int right_val = ((Ad_Integer_Object*)right)->value;
    Ad_String_Object* obj = new Ad_String_Object(left_val + std::to_string(right_val));
    garbageCollector->addObject(obj);
    return obj;
}

Ad_Object* Evaluator::EvalIntAndStringInfixExpression(AdInfixOp op, Ad_Object* left, Ad_Object* right) {
    if (op != AdInfixOp::Add) {
        return NULL;
    }
    int left_val = ((Ad_Integer_Object*)left)->value;
    std::string right_val = ((Ad_String_Object*)right)->value;
    Ad_String_Object* obj = new Ad_String_Object(std::to_string(left_val) + right_val);
    garbageCollector->addObject(obj);
    return obj;
}

Ad_Object* Evaluator::EvalFloatInfixExpression(AdInfixOp op, Ad_Object* left, Ad_Object* right) {
    float left_val = ((Ad_Float_Object*)left)->value;
    float right_val = ((Ad_Float_Object*)right)->value;
    switch (op) {
        case AdInfixOp::Add: {
            Ad_Float_Object* obj = new Ad_Float_Object(left_val + right_val);
            garbageCollector->addObject(obj);
            return obj;
        }
        case AdInfixOp::Sub: {
            Ad_Float_Object* obj = new Ad_Float_Object(left_val - right_val);
            garbageCollector->addObject(obj);
            return obj;
        }
        case AdInfixOp::Mul: {
            Ad_Float_Object* obj = new Ad_Float_Object(left_val * right_val);
            garbageCollector->addObject(obj);
            return obj;
        }
        case AdInfixOp::Div: {
            Ad_Float_Object* obj = new Ad_Float_Object(left_val / right_val);
            garbageCollector->addObject(obj);
            return obj;
        }
        case AdInfixOp::Lt:
            return NativeBoolToBooleanObject(left_val < right_val);
        case AdInfixOp::Gt:
            return NativeBoolToBooleanObject(left_val > right_val);
        case AdInfixOp::Lte:
            return NativeBoolToBooleanObject(left_val <= right_val);
        case AdInfixOp::Gte:
            return NativeBoolToBooleanObject(left_val >= right_val);
        case AdInfixOp::Eq:
            return NativeBoolToBooleanObject(left_val == right_val);
        case AdInfixOp::Ne:
            return NativeBoolToBooleanObject(left_val != right_val);
        default:
            return NULL;
    }
}

Ad_Object* Evaluator::EvalHashInfixExpression(AdInfixOp op, Ad_Object* left, Ad_Object* right) {
    std::unordered_map<std::string, HashPair> left_pairs = ((Ad_Hash_Object*)left)->pairs;
    std::unordered_map<std::string, HashPair> right_pairs = ((Ad_Hash_Object*)right)->pairs;
    if (op == AdInfixOp::Eq) {
        if (left_pairs.size() != right_pairs.size()) {
            return &FALSE;
        }
        for (std::unordered_map<std::string, HashPair>::iterator it = left_pairs.begin(); it != left_pairs.end(); ++it) {
            std::unordered_map<std::string, HashPair>::iterator right_it = right_pairs.find(it->first);
            if (right_it == right_pairs.end()) {
                return &FALSE;
            }
            Ad_Object* keys_equal = EvalInfixExpression(AdInfixOp::Eq, it->second.key, right_it->second.key);
            if (!IsTruthy(keys_equal)) {
                return &FALSE;
            }
            Ad_Object* values_equal = EvalInfixExpression(AdInfixOp::Eq, it->second.value, right_it->second.value);
            if (!IsTruthy(values_equal)) {
                return &FALSE;
            }
        }
        return &TRUE;
    }
    if (op == AdInfixOp::Ne) {
        Ad_Object* equals = EvalHashInfixExpression(AdInfixOp::Eq, left, right);
        if (equals == nullptr) {
            return nullptr;
        }
        return NativeBoolToBooleanObject(equals == &FALSE);
    }
    return nullptr;
}

Ad_Object* Evaluator::EvalNullInfixExpression(AdInfixOp op, Ad_Object* left, Ad_Object* right) {
    if (op == AdInfixOp::Eq) {
        if (left->type == OBJ_NULL && right->type == OBJ_NULL) {
            return &TRUE;
        }
        return &FALSE;
    }
    if (op == AdInfixOp::Ne) {
        if (left->type == OBJ_NULL && right->type == OBJ_NULL) {
            return &FALSE;
        }
        return &TRUE;
    }
    return &NULLOBJECT;
}

Ad_Object* Evaluator::EvalPrefixExpression(std::string _operator, Ad_Object* right) {
    if (_operator == "!") {
        return EvalBangOperatorExpression(right);
    }
    if (_operator == "-") {
        return EvalMinusPrefixOperatorExpression(right);
    }
    return NewError("unknown operator: " + _operator + object_type_map[right->type]);
}

Ad_Object* Evaluator::EvalBangOperatorExpression(Ad_Object* right) {
    if(!right) {
        return &TRUE;
    }
    if (((Ad_Boolean_Object*)right)->value == true) {
        return &FALSE;
    }
    if (((Ad_Boolean_Object*)right)->value == false) {
        return &TRUE;
    }
    return &FALSE;
}

Ad_Object* Evaluator::EvalMinusPrefixOperatorExpression(Ad_Object* right) {
    if (((Ad_Integer_Object*)right)->type != OBJ_INT) {
        return NULL;
    }
    int value = ((Ad_Integer_Object*)right)->value;
    return ad_make_integer(garbageCollector, -value);
}

Ad_Object* Evaluator::EvalIdentifier(Ad_AST_Node* node, Environment &env) {
    Ad_Object* obj;
    obj = NULL;
    obj = env.Get(((Ad_AST_Identifier*)node)->token.literal);
    if (obj != NULL) return obj;
    if (builtins_map.find(((Ad_AST_Identifier*)node)->token.literal) != builtins_map.end()) {
        return builtins_map[((Ad_AST_Identifier*)node)->token.literal];
        //return NULL;
    }
    obj = new Ad_Error_Object("variable " + ((Ad_AST_Identifier*)node)->token.literal + " undefined.");
    garbageCollector->addObject(obj);
    //obj = &NULLOBJECT;
    //obj = new Ad_Null_Object();
    return obj;
}

Ad_Object* Evaluator::EvalIfExpression(Ad_AST_Node* node, Environment &env) {
    Ad_Object* condition = Eval(((Ad_AST_IfExpression*)node)->condition, env);
    if (IsError(condition)) {
        return NULL;
    }
    if (IsTruthy(condition)) {
        return Eval(((Ad_AST_IfExpression*)node)->consequence, env);
    } else {
        if (((Ad_AST_IfExpression*)node)->alternative) {
            return Eval(((Ad_AST_IfExpression*)node)->alternative, env);
        }
    }
    return NULL;
}

Ad_Object* Evaluator::EvalBlockStatement(Ad_AST_Node* node, Environment &env) {
    Ad_AST_BlockStatement* block = (Ad_AST_BlockStatement*)node;
    Ad_Object* result = NULL;
    for (size_t i = 0; i < block->statements.size(); ++i) {
        try {
            result = Eval(block->statements[i], env);
        } catch (AdSuspendRequest& sr) {
            auto prev = std::move(sr.resume_cont);
            bool done_after = sr.done_after;
            sr.done_after = false;
            Environment* env_c = &env;
            Ad_AST_BlockStatement* blk = block;
            size_t idx = i;
            sr.resume_cont = [prev = std::move(prev), done_after, env_c, blk, idx](Ad_Object* rv) {
                Evaluator* ev = g_tls_evaluator;
                Ad_Object* cur = prev ? prev(rv) : rv;
                if (done_after) {
                    return cur;
                }
                for (size_t j = idx + 1; j < blk->statements.size(); ++j) {
                    try {
                        Ad_Object* r = ev->Eval(blk->statements[j], *env_c);
                        if (r && (r->type == OBJ_RETURN_VALUE || r->type == OBJ_BREAK || r->type == OBJ_CONTINUE)) {
                            return r;
                        }
                        cur = r;
                    } catch (AdSuspendRequest& sr2) {
                        auto prev2 = std::move(sr2.resume_cont);
                        bool done2 = sr2.done_after;
                        sr2.done_after = false;
                        Environment* env2 = env_c;
                        Ad_AST_BlockStatement* blk2 = blk;
                        size_t idx2 = j;
                        sr2.resume_cont = [prev2 = std::move(prev2), done2, env2, blk2, idx2](Ad_Object* rv2) {
                            Evaluator* ev2 = g_tls_evaluator;
                            Ad_Object* cur2 = prev2 ? prev2(rv2) : rv2;
                            if (done2) {
                                return cur2;
                            }
                            for (size_t k = idx2 + 1; k < blk2->statements.size(); ++k) {
                                Ad_Object* r2 = ev2->Eval(blk2->statements[k], *env2);
                                if (r2 && (r2->type == OBJ_RETURN_VALUE || r2->type == OBJ_BREAK || r2->type == OBJ_CONTINUE)) {
                                    return r2;
                                }
                                cur2 = r2;
                            }
                            if (FREE_BLOCK_STATEMENT_EVAL_STATEMENT_RESULTS) {
                                return static_cast<Ad_Object*>(NULL);
                            }
                            return cur2;
                        };
                        throw;
                    }
                }
                if (FREE_BLOCK_STATEMENT_EVAL_STATEMENT_RESULTS) {
                    return static_cast<Ad_Object*>(NULL);
                }
                return cur;
            };
            throw;
        }
        if (result && result->type == OBJ_RETURN_VALUE) {
            return result;
        }
        if (result && result->type == OBJ_BREAK) {
            return result;
        }
        if (result && result->type == OBJ_CONTINUE) {
            return result;
        }
    }
    if (FREE_BLOCK_STATEMENT_EVAL_STATEMENT_RESULTS) {
        return NULL;
    }
    return result;
}

std::vector<Ad_Object*> Evaluator::EvalExpressions(std::vector<Ad_AST_Node*> args, Environment &env) {
    std::vector<Ad_Object*> res;
    for (std::vector<Ad_AST_Node*>::iterator it = args.begin() ; it != args.end(); ++it) {
        Ad_AST_Node *node = *it;
        Ad_Object* evaluated = Eval(node, env);
        if (IsError(evaluated)) {
            std::vector<Ad_Object*> error_res;
            error_res.push_back(evaluated);
            return error_res;
        }
        res.push_back(evaluated);
    }
    return res;
}

static bool bind_missing_defaults(Evaluator* ev, Ad_Function_Object* func_obj, std::vector<Ad_Object*>& args,
                                   const std::unordered_map<std::string, Ad_Object*>& kw_args, Environment& env,
                                   bool method_style, Ad_Object** error_out) {
    int remaining_params = static_cast<int>(func_obj->params.size());
    for (Ad_AST_Node* param : func_obj->params) {
        if (kw_args.find(param->TokenLiteral()) != kw_args.end()) {
            remaining_params--;
        }
    }
    const int default_count = static_cast<int>(func_obj->default_params.size());
    if (remaining_params > static_cast<int>(args.size()) + default_count) {
        return false;
    }
    const int first_used = method_style
        ? default_count - remaining_params + static_cast<int>(args.size())
        : default_count - static_cast<int>(func_obj->params.size()) + static_cast<int>(args.size());
    for (int i = 0; i < default_count; ++i) {
        if (i < first_used) {
            continue;
        }
        Ad_Object* evaluated = ev->Eval(func_obj->default_params[static_cast<size_t>(i)], env);
        if (ev->IsError(evaluated)) {
            *error_out = evaluated;
            return true;
        }
        args.push_back(evaluated);
    }
    return true;
}

Ad_Object* Evaluator::ApplyFunction(Ad_Object* func, const std::vector<Ad_Object*>& args_in, const std::unordered_map<std::string, Ad_Object*>& kw_args, Environment &env) {
    ad_task_checkpoint();
    std::vector<Ad_Object*> args = args_in;
    if (func->type == OBJ_FUNCTION) {
        Ad_Function_Object* func_obj = (Ad_Function_Object*) func;
        if (func_obj->is_async && task_scheduler_ && !g_ad_apply_function_disable_async) {
            auto state = make_task_eval_state(this);
            Environment* call_env = &env;
            std::shared_ptr<AdTaskHandle> h = state->sched->submitPreemptible(
                [state, func, args = args_in, kw_args, call_env](const std::shared_ptr<AdTaskHandle>& handle, size_t budget) {
                    handle->frontend_kind = AdTaskFrontendKind::Eval;
                    handle->frontend_state = state;
                    AdTaskExecutionContext ctx;
                    ctx.task = handle;
                    ctx.checkpoint_budget = budget;
                    ctx.remaining_budget = budget;
                    Evaluator inner;
                    inner.setGarbageCollector(state->gc.get());
                    inner.task_scheduler_ = state->sched;
                    inner.eval_program_root_ = state->prog;
                    return inner.runWorkSlice(ctx, [&]() {
                        g_ad_apply_function_disable_async = true;
                        Ad_Object* r = inner.ApplyFunction(func, args, kw_args, *call_env);
                        g_ad_apply_function_disable_async = false;
                        return r;
                    });
                });
        Ad_Task_Object* t = new Ad_Task_Object();
        t->handle = std::move(h);
        t->handle->kept_alive.push_back(func);
        for (Ad_Object* arg : args_in) {
            t->handle->kept_alive.push_back(arg);
        }
        garbageCollector->addObject(t);
        return t;
        }
        g_ad_apply_function_disable_async = false;
        Ad_Object* default_error = nullptr;
        if (!bind_missing_defaults(this, func_obj, args, kw_args, env, false, &default_error)) {
            Ad_Error_Object *obj = new Ad_Error_Object("some error message here");
            garbageCollector->addObject(obj);
            return obj;
        }
        if (default_error != nullptr) {
            return default_error;
        }
        Environment* extendedEnv = extendFunctionEnv(func, args);

        for (auto& it : kw_args) {
            extendedEnv->Set(it.first, it.second);
        }

        Ad_INCREF(extendedEnv);
        garbageCollector->addEnvironment(extendedEnv);
        garbageCollector->scheduleEnvironmentToDECREF(extendedEnv);
        Ad_Object* evaluated = Eval(func_obj->body, *extendedEnv);
        /*if (evaluated == NULL) {
            // TODO: vet this agains python and java versions
            // TODO: maybe this check need to be added in ApplyMethod also
            return &NULLOBJECT;
        }*/
        return UnwrapReturnValue(evaluated, extendedEnv);
    }
    if (func->type == OBJ_BUILTIN) {
        Ad_Builtin_Object* builtinObject = (Ad_Builtin_Object*) func;
        if (builtinObject->acceptedNumbersOfArguments.size() != 0 &&
                !validateNumberOfArguments(builtinObject->acceptedNumbersOfArguments, args.size())) {
            Ad_Error_Object *obj = new Ad_Error_Object("builtin signature unrecognized, different number of params");
            garbageCollector->addObject(obj);
            return obj;
        }
        Ad_Object* result = builtinObject->builtin_function(args, &env, garbageCollector);
        return result;
    }
    if (func->type == OBJ_CLASS) {
        Environment* instance_environment = new Environment();
        instance_environment->ref_count = 1;
        garbageCollector->addEnvironment(instance_environment);
        Ad_Class_Object* klass_object = (Ad_Class_Object*) func;
        Ad_AST_Identifier* klass_ident = (Ad_AST_Identifier*) klass_object->name;
        Ad_Class_Instance* klass_instance = new Ad_Class_Instance(klass_ident->value, klass_object, instance_environment);
        klass_instance->instance_environment->isInstanceEnvironment = true;
        klass_instance->instance_environment->owningInstanceEnvironment = klass_instance;
        garbageCollector->addObject(klass_instance);
        std::vector<Ad_AST_Node*> attributes = klass_object->attributes;
        updateInstanceWithInheritedClasses(klass_instance, env);
        for (std::vector<Ad_AST_Node*>::iterator it = attributes.begin(); it != attributes.end(); ++it) {
            Ad_AST_Node *node = *it;
            if (node->type == ST_ASSIGN_STATEMENT) {
                Ad_AST_AssignStatement* assign_statement = (Ad_AST_AssignStatement*) node;
                klass_instance->instance_environment->outer = resolveGlobalEnvironment(&env);
                Ad_Object* evaluated = Eval(assign_statement->value, *klass_instance->instance_environment);
                Ad_AST_Identifier* assign_ident = (Ad_AST_Identifier*) assign_statement->name;
                std::string key = assign_ident->value;
                //klass_instance->instance_environment->Set(key, evaluated);
                klass_instance->instance_environment->setLocalParam(key, evaluated);
            }
            if (node->type == ST_EXPRESSION_STATEMENT) {
                Ad_AST_ExpressionStatement * expression_statement = (Ad_AST_ExpressionStatement*) node;
                if (expression_statement->expression->type == ST_ASSIGN_STATEMENT) {
                    Ad_AST_AssignStatement* assign_statement = (Ad_AST_AssignStatement*) expression_statement->expression;
                    klass_instance->instance_environment->outer = resolveGlobalEnvironment(&env);
                    Ad_Object* evaluated = Eval(assign_statement->value, *klass_instance->instance_environment);
                    Ad_AST_Identifier* assign_ident = (Ad_AST_Identifier*) assign_statement->name;
                    std::string key = assign_ident->value;
                    //std::cout << key << "\n";
                    //klass_instance->instance_environment->Set(key, evaluated);
                    klass_instance->instance_environment->setLocalParam(key, evaluated);
                }
            }
        }
        std::vector<Ad_AST_Node*> methods = klass_object->methods;
        for (std::vector<Ad_AST_Node*>::iterator it = methods.begin(); it != methods.end(); ++it) {
            Ad_AST_Def_Statement* def_stmt = (Ad_AST_Def_Statement*) *it;
            Ad_Function_Object* method_obj = new Ad_Function_Object(def_stmt->parameters, def_stmt->default_params, def_stmt->body, klass_instance->instance_environment);
            method_obj->is_async = def_stmt->is_async;
            garbageCollector->addObject(method_obj);
            Ad_AST_Identifier* def_ident = (Ad_AST_Identifier*) def_stmt->name;
            //std::cout << def_ident->value << "\n";
            klass_instance->instance_environment->setLocalParam(def_ident->value, method_obj);
        }
        Ad_Object* constructorReturn = CallInstanceConstructor(klass_instance, args, kw_args, env);
        if (IsError(constructorReturn)) {
            // TODO: mark and sweep cleanup
            //free_Ad_Object_memory(klass_instance);
            return constructorReturn;
        }
        return klass_instance;
    }
    if (func->type == OBJ_NULL) {
        // TODO: mark and sweep cleanup
        //for (int i = 0; i < args.size(); i++) free_Ad_Object_memory(args[i]);
        Ad_Object *result = new Ad_Error_Object("function not found");
        garbageCollector->addObject(result);
        return result;
    }
    return NULL;
}

Ad_Object* Evaluator::CallInstanceConstructor(Ad_Object* klass_instance, std::vector<Ad_Object*> args, std::unordered_map<std::string, Ad_Object*> kw_args, Environment &env) {
    Environment* instance_environment = ((Ad_Class_Instance*) klass_instance)->instance_environment;
    Ad_Object* klass_method = instance_environment->lookupConstructor();
    if (klass_method != NULL) {
        // a method named constructor was found, calling it
        if (args.size() == 1 && IsError(args[0])) {
            return args[0];
        }
        std::unordered_map<std::string, Ad_Object*> kw_objs;
        /*for (int i = 0; i < currentMemberAccess->kw_args.size(); i++) {
            Ad_AST_AssignStatement *assignStatement = (Ad_AST_AssignStatement*) currentMemberAccess->kw_args.at(i);
            kw_objs.insert(std::pair(assignStatement->name->TokenLiteral(), Eval(assignStatement->value, env)));
        }*/
        Environment* global = resolveGlobalEnvironment(&env);
        if (global != NULL && global->isGlobalEnvironment) {
            instance_environment->outer = global;
        }
        return ApplyMethod(klass_method, args, kw_args, *instance_environment);
    }
    return NULL;
}

Ad_Object* Evaluator::ApplyMethod(Ad_Object* func, const std::vector<Ad_Object*>& args_in, const std::unordered_map<std::string, Ad_Object*>& kw_args, Environment &env) {
    ad_task_checkpoint();
    if (func->type == OBJ_FUNCTION) {
        Ad_Function_Object* func_obj = (Ad_Function_Object*) func;
        if (func_obj->is_async && task_scheduler_ && !g_ad_apply_method_disable_async) {
            auto state = make_task_eval_state(this);
            Environment* call_env = &env;
            std::shared_ptr<AdTaskHandle> h = state->sched->submitPreemptible(
                [state, func, args = args_in, kw_args, call_env](const std::shared_ptr<AdTaskHandle>& handle, size_t budget) {
                    handle->frontend_kind = AdTaskFrontendKind::Eval;
                    handle->frontend_state = state;
                    AdTaskExecutionContext ctx;
                    ctx.task = handle;
                    ctx.checkpoint_budget = budget;
                    ctx.remaining_budget = budget;
                    Evaluator inner;
                    inner.setGarbageCollector(state->gc.get());
                    inner.task_scheduler_ = state->sched;
                    inner.eval_program_root_ = state->prog;
                    return inner.runWorkSlice(ctx, [&]() {
                        g_ad_apply_method_disable_async = true;
                        Ad_Object* r = inner.ApplyMethod(func, args, kw_args, *call_env);
                        g_ad_apply_method_disable_async = false;
                        return r;
                    });
                });
            Ad_Task_Object* t = new Ad_Task_Object();
            t->handle = std::move(h);
            t->handle->kept_alive.push_back(func);
            for (Ad_Object* arg : args_in) {
                t->handle->kept_alive.push_back(arg);
            }
            garbageCollector->addObject(t);
            return t;
        }
        g_ad_apply_method_disable_async = false;
        std::vector<Ad_Object*> args = args_in;
        Ad_Object* default_error = nullptr;
        if (!bind_missing_defaults(this, func_obj, args, kw_args, env, true, &default_error)) {
            Ad_Error_Object *obj = new Ad_Error_Object("some error message here");
            garbageCollector->addObject(obj);
            return obj;
        }
        if (default_error != nullptr) {
            return default_error;
        }

        // Prefer the instance environment as the enclose target. Keep instance.outer
        // permanently on the global env — never point it at a caller frame, and do not
        // temporarily null/swap it (that races with concurrent __thread workers).
        Environment* enclose = &env;
        if (!enclose->isInstanceEnvironment && enclose->outer != NULL && enclose->outer->isInstanceEnvironment) {
            enclose = enclose->outer;
        }
        if (enclose->isInstanceEnvironment) {
            Environment* global = resolveGlobalEnvironment(enclose->outer != NULL ? enclose->outer : enclose);
            if (global != NULL && global->isGlobalEnvironment) {
                enclose->outer = global;
            }
        }

        Environment* extendedEnv = ExtendMethodEnv(func, args, *enclose);

        for (auto& it : kw_args) {
            extendedEnv->Set(it.first, it.second);
        }

        Ad_Object* evaluated = Eval(((Ad_Function_Object*)func)->body, *extendedEnv);
        garbageCollector->addEnvironment(extendedEnv);
        return UnwrapReturnValue(evaluated, extendedEnv);
    }
    return NULL;
}

Environment* Evaluator::ExtendMethodEnv(Ad_Object* func, std::vector<Ad_Object*> args_objs, Environment& env) {
    Ad_Function_Object* func_obj = (Ad_Function_Object*) func;
    // Enclose the instance environment, never the calling method/function frame.
    // Callers may pass a method frame whose outer is the instance env.
    Environment* enclose = &env;
    if (!enclose->isInstanceEnvironment && enclose->outer != NULL && enclose->outer->isInstanceEnvironment) {
        enclose = enclose->outer;
    }
    Environment* extended = newEnclosedEnvironmentUnfreeable(enclose);
    extended->store.reserve(func_obj->params.size());
    int i = 0;
    for (std::vector<Ad_AST_Node*>::iterator it = func_obj->params.begin() ; it != func_obj->params.end(); ++it) {
        if (i >= args_objs.size()) {
            break;
        }
        extended->setLocalParam((*it)->TokenLiteral(), args_objs[i]);
        ++i;
    }
    return extended;
}

Ad_Object* Evaluator::UnwrapReturnValue(Ad_Object* obj, Environment *env) {
    if (obj == NULL) return obj; // found when doing the Java implementation
    if (obj->Type() == OBJ_RETURN_VALUE) {
        Ad_Object* returned_obj = ((Ad_ReturnValue_Object*)obj)->value;
        // TODO: mark and sweep cleanup
        //free_Ad_Object_memory(obj);
        if (returned_obj->type == OBJ_FUNCTION) {
            if (!env->isGlobalEnvironment) {
                /* function objects have a reference to their enclosing environment, so i need to make sure that environment is not garbage collected */
                Ad_INCREF(env);
            }
        }
        return returned_obj;
    }
    return obj;
}

/*Environment Evaluator::ExtendFunctionEnv(Ad_Object* func, std::vector<Ad_Object*> args) {
    Ad_Function_Object* func_obj = (Ad_Function_Object*) func;
    Environment extended = NewEnclosedEnvironment(func_obj->env);
    int i = 0;
    for (std::vector<Ad_AST_Node*>::iterator it = func_obj->params.begin() ; it != func_obj->params.end(); ++it) {
        extended.setLocalParam((*it)->TokenLiteral(), args[i++]);
    }
    return extended;
}*/

Environment* Evaluator::extendFunctionEnv(Ad_Object* func, std::vector<Ad_Object*> args) {
    // arguments is the list of evaluated object passed as arguments
	// evalIdentifier returns the env.get object, this is why lists are passed as pseudo-"reference"
	// class instances have an internal env, that's why class instances are passed as pseudo-"reference"
	// ints are passed just the same, but all changing operation produce a new object
    Ad_Function_Object* func_obj = (Ad_Function_Object*) func;
    Environment* extended = newEnclosedEnvironment(func_obj->env);
    extended->store.reserve(func_obj->params.size());
    Ad_INCREF(func_obj->env);
    int i = 0;
    for (std::vector<Ad_AST_Node*>::iterator it = func_obj->params.begin() ; it != func_obj->params.end(); ++it) {
        if (i >= args.size()) {
            break;
        }
        extended->setLocalParam((*it)->TokenLiteral(), args[i++]);
    }
    return extended;
}

Ad_Object* Evaluator::EvalWhileExpression(Ad_AST_Node* node, Environment &env) {
    //executionTimeProfiling.start("EvalWhileExpression");
    Ad_Object* condition = Eval(((Ad_AST_WhileExpression*)node)->condition, env);
    if (IsError(condition)) {
        return NULL;
    }
    while (IsTruthy(condition)) {
        ad_task_checkpoint();
        // this needs to be handled just like EvalProgram or else i'll have a memory leak
        Ad_Object* result;
        result = Eval(((Ad_AST_WhileExpression*)node)->consequence, env);
        if (result != NULL && result->Type() == OBJ_SIGNAL) return result; // exit() builtin was used in order to trigger the stopping of the process
        if (result != NULL && result->Type() == OBJ_RETURN_VALUE) return result; // if a return is encountered in the block statement then that's the object the eval block must return
        if (result != NULL && result->Type() == OBJ_BREAK) {
            // TODO: mark and sweep cleanup
            //free_Ad_Object_memory(result);
            return NULL;
        }
        if (result != NULL && result->Type() == OBJ_CONTINUE) {
            // TODO: mark and sweep cleanup
            //free_Ad_Object_memory(result);
        }
        condition = Eval(((Ad_AST_WhileExpression*)node)->condition, env);
    }
    //executionTimeProfiling.stop("EvalWhileExpression");
    return NULL;
}

Ad_Object* Evaluator::evalIndexExpression(Ad_AST_Node* node, Environment* env) {

    Ad_Object* left = Eval(((Ad_AST_IndexExpression*)node)->left, *env);
    if (IsError(left)) return left;
    Ad_Object* index = Eval(((Ad_AST_IndexExpression*)node)->index, *env);
    if (IsError(index)) return index;

    Ad_AST_IndexExpression *expr = (Ad_AST_IndexExpression*) node;
    if (expr->indexEnd != NULL) {
        Ad_Object *indexEnd = Eval(expr->indexEnd, *env);
        Ad_Object *step = NULL;
        if (expr->step != NULL) {
            step = Eval(expr->step, *env);
        }

        if (left->type == OBJ_LIST && index->type == OBJ_INT && indexEnd->type == OBJ_INT && (step == NULL || step->type == OBJ_INT)) {
            Ad_Object *result = evalSubListIndexExpression(left, index, indexEnd, step);
            garbageCollector->addObject(result);
            return result;
        }

        if (left->type == OBJ_LIST && index->type == OBJ_NULL && indexEnd->type == OBJ_INT && (step == NULL || step->type == OBJ_INT)) {
            Ad_Object *result = evalSubListIndexExpressionWithIndexStartMissing(left, index, indexEnd, step);
            garbageCollector->addObject(result);
            return result;
        }

        if (left->type == OBJ_LIST && index->type == OBJ_INT && indexEnd->type == OBJ_NULL && (step == NULL || step->type == OBJ_INT)) {
            Ad_Object *result = evalSubListIndexExpressionWithIndexEndMissing(left, index, indexEnd, step);
            garbageCollector->addObject(result);
            return result;
        }

        if (left->type == OBJ_LIST && index->type == OBJ_NULL && indexEnd->type == OBJ_NULL && (step == NULL || step->type == OBJ_INT)) {
            Ad_Object *result = evalSubListIndexExpressionWithIndexStartAndIndexEndMissing(left, index, indexEnd, step);
            garbageCollector->addObject(result);
            return result;
        }

        if (left->type == OBJ_LIST && index->type == OBJ_NULL && indexEnd->type == OBJ_NULL && (step == NULL || step->type == OBJ_NULL)) {
            Ad_Object *result = evalSubListIndexExpressionWithAllMissing(left, index, indexEnd, step);
            garbageCollector->addObject(result);
            return result;
        }

        if (left->type == OBJ_STRING && index->type == OBJ_INT && indexEnd->type == OBJ_INT && (step == NULL || step->type == OBJ_INT)) {
            Ad_Object *result = evalSubStringIndexExpression(left, index, indexEnd, step);
            garbageCollector->addObject(result);
            return result;
        }

        if (left->type == OBJ_STRING && index->type == OBJ_NULL && indexEnd->type == OBJ_INT && (step == NULL || step->type == OBJ_INT)) {
            Ad_Object *result = evalSubStringIndexExpressionWithIndexStartMissing(left, index, indexEnd, step);
            garbageCollector->addObject(result);
            return result;
        }

        if (left->type == OBJ_STRING && index->type == OBJ_INT && indexEnd->type == OBJ_NULL && (step == NULL || step->type == OBJ_INT)) {
            Ad_Object *result = evalSubStringIndexExpressionWithIndexEndMissing(left, index, indexEnd, step);
            garbageCollector->addObject(result);
            return result;
        }

        if (left->type == OBJ_STRING && index->type == OBJ_NULL && indexEnd->type == OBJ_NULL && (step == NULL || step->type == OBJ_INT)) {
            Ad_Object *result = evalSubStringIndexExpressionWithIndexAndIndexEndMissing(left, index, indexEnd, step);
            garbageCollector->addObject(result);
            return result;
        }

        if (left->type == OBJ_STRING && index->type == OBJ_NULL && indexEnd->type == OBJ_NULL && (step == NULL || step->type == OBJ_NULL)) {
            Ad_Object *result = evalSubStringIndexExpressionWithAllMissing(left, index, indexEnd, step);
            garbageCollector->addObject(result);
            return result;
        }
    }

    if (left->type == OBJ_LIST && index->type == OBJ_INT) {
        return EvalListIndexExpression(left, index);
    }
    if (left->type == OBJ_HASH) {
        return EvalHashIndexExpression(left, index);
    }
    if (left->type == OBJ_STRING) {
        return evalStringIndexExpression(left, index);
    }
    // addig free calls here for freeing temp objects(like the index int) were allocated for evaluating an index expression
    // TODO: mark and sweep cleanup
    //free_Ad_Object_memory(left); // this should have ref_count > 0 if store in a context variable
    //free_Ad_Object_memory(index);

    // this should return an Ad_Error_Object
    return NULL;
}

Ad_Object* Evaluator::EvalListIndexExpression(Ad_Object* left, Ad_Object* index) {
    int max = ((Ad_List_Object*)left)->elements.size();
    int idx = ((Ad_Integer_Object*)index)->value;
    if (idx < 0 || idx >= max) return NULL;
    // TODO: mark and sweep cleanup
    //free_Ad_Object_memory(left); // this should have ref_count > 0 if store in a context variable
    //free_Ad_Object_memory(index);
    return ((Ad_List_Object*)left)->elements.at(idx);
}

Ad_Object* Evaluator::EvalHashLiteral(Ad_AST_Node* node, Environment &env) {
    std::unordered_map<std::string, HashPair> pairs;
    for(std::unordered_map<Ad_AST_Node*, Ad_AST_Node*>::iterator it = ((Ad_AST_HashLiteral*)node)->pairs.begin(); it != ((Ad_AST_HashLiteral*)node)->pairs.end(); ++it) {
        Ad_Object* key = Eval(it->first, env);
        if (IsError(key)) {
            return key;
        }
        Ad_Object* value = Eval(it->second, env);
        if (IsError(value)) {
            return value;
        }
        std::hash<std::string> hash_string;
        HashPair hash_pair(key, value);
        pairs.insert(std::make_pair(std::to_string(hash_string(key->Hash())), hash_pair)); // value needs to be a HashPair
    }
    Ad_Hash_Object* hash = new Ad_Hash_Object(pairs);
    garbageCollector->addObject(hash);
    return hash;
}

Ad_Object* Evaluator::EvalHashIndexExpression(Ad_Object* left, Ad_Object* index) {
    std::hash<std::string> hash_string;
    Ad_Object* result = ((Ad_Hash_Object*)left)->pairs[std::to_string(hash_string(index->Hash()))].value;

    // TODO: mark and sweep cleanup
    //free_Ad_Object_memory(left); // this should have ref_count > 0 if store in a context variable
    //free_Ad_Object_memory(index);
    return result;
}

Ad_Object* Evaluator::evalStringIndexExpression(Ad_Object* left, Ad_Object* index) {
    Ad_String_Object* obj = (Ad_String_Object*) left;
    int idx = ((Ad_Integer_Object*)index)->value;
    if (idx < 0 || idx >= obj->value.size()) return &NULLOBJECT;
    Ad_Object* result = new Ad_String_Object(obj->value.substr(idx, 1));
    garbageCollector->addObject(result);
    // TODO: mark and sweep cleanup
    //free_Ad_Object_memory(left);
    //free_Ad_Object_memory(index);
    return result;
}

Ad_Object* Evaluator::EvalAssignStatement(Ad_AST_Node* node, Environment &env) {
    Ad_AST_AssignStatement* assign_statement = (Ad_AST_AssignStatement*)node;
    if (assign_statement->name->type == ST_INDEX_EXPRESSION) {
        return EvalIndexExpressionAssign(node, env);
    } else if (assign_statement->name->type == ST_MEMBER_ACCESS) {
        if (((Ad_AST_MemberAccess*)(assign_statement->name))->owner->type == ST_THIS_EXPRESSION) {
            Ad_AST_MemberAccess* member_access = (Ad_AST_MemberAccess*) assign_statement->name;
            Ad_AST_Node* klass_member = member_access->member;
            Ad_Object* obj = Eval(assign_statement->value, env);
            //env.outer->Set(((Ad_AST_Identifier*)klass_member)->value, obj);
            if (env.isInstanceEnvironment) {
                env.setLocalParam(((Ad_AST_Identifier*)klass_member)->value, obj);
            } else if (env.outer->isInstanceEnvironment) {
                env.outer->setLocalParam(((Ad_AST_Identifier*)klass_member)->value, obj);
            }
        } else if (((Ad_AST_MemberAccess*)(assign_statement->name))->owner->type == ST_SUPER_EXPRESSION) {
            //std::cout << "evaluating an assign statement on a super() expression\n";
            Ad_AST_MemberAccess *member_access = (Ad_AST_MemberAccess*) assign_statement->name;
            Ad_AST_Super_Expression *superExpression = (Ad_AST_Super_Expression*) member_access->owner;
            Environment *parentKlassEnv = env.outer->getSibling(superExpression->target->TokenLiteral());
            Ad_AST_Identifier *member = (Ad_AST_Identifier*) member_access->member;
            Ad_Object *obj = Eval(assign_statement->value, env);
            parentKlassEnv->Set(member->value, obj);
        } else if (((Ad_AST_MemberAccess*)(assign_statement->name))->owner->type == ST_MEMBER_ACCESS) {
            //std::cout << "do a recursive member access assignment\n";
            return recursiveMemberAccessAssign(node, &env);
        } else {
            Ad_AST_MemberAccess* member_access = (Ad_AST_MemberAccess*) assign_statement->name;
            Ad_AST_Identifier* owner = (Ad_AST_Identifier*) member_access->owner;
            Ad_Class_Instance* klass_instance = (Ad_Class_Instance*) env.Get(owner->value);
            Ad_AST_Node* klass_member = member_access->member;
            Environment* klass_environment = klass_instance->instance_environment;
            Ad_Object* obj = Eval(assign_statement->value, env);
            klass_environment->Set(((Ad_AST_Identifier*)klass_member)->value, obj);
        }
    } else {
        Ad_Object* obj = Eval(assign_statement->value, env);
        if (IsError(obj)) {
            return obj;
        }
        Ad_AST_Identifier* identifier = (Ad_AST_Identifier*)assign_statement->name;
        if (assign_statement->value->type == ST_IDENTIFIER && obj->type == OBJ_INT) {
            // TODO: verify this
            env.Set(identifier->value, obj->copy(garbageCollector));
        } else {
            env.Set(identifier->value, obj);
        }
    }
    return NULL;
}

Ad_Object* Evaluator::EvalIndexExpressionAssign(Ad_AST_Node* node, Environment &env) {
    Ad_AST_AssignStatement *assign_statement = (Ad_AST_AssignStatement*)node;
    Ad_AST_IndexExpression *index_expression = (Ad_AST_IndexExpression*)assign_statement->name;
    Ad_Object* obj = Eval(index_expression->left, env);
    if (IsError(obj)) return obj;
    Ad_Object* index = Eval(index_expression->index, env);
    if (IsError(index)) return index;
    if (obj->Type() == OBJ_LIST) {
        int idx = ((Ad_Integer_Object*)index)->value;
        Ad_Object* value = Eval(((Ad_AST_AssignStatement*)node)->value, env);
        Ad_List_Object* list_obj = (Ad_List_Object*)obj;
        list_obj->elements[idx] = value;
        // TODO: mark and sweep cleanup
        //free_Ad_Object_memory(index);
        // TODO: mark and sweep cleanup
        //free_Ad_Object_memory(old_obj);
    }
    if (obj->Type() == OBJ_HASH) {
        std::hash<std::string> hash_string;
        Ad_Object* value = Eval(((Ad_AST_AssignStatement*)node)->value, env);
        HashPair hash_pair(index, value);
        Ad_Hash_Object* hash_obj = (Ad_Hash_Object*)obj;
        std::string hash = std::to_string(hash_string(index->Hash()));

        std::unordered_map<std::string, HashPair>::iterator it = hash_obj->pairs.find(hash);

        if (it == hash_obj->pairs.end()) {
            hash_obj->pairs.insert(std::make_pair(hash, hash_pair));
        } else {
            HashPair old_hash_pair = it->second;
            // TODO: mark and sweep cleanup
            //free_Ad_Object_memory(old_hash_pair.key);
            //free_Ad_Object_memory(old_hash_pair.value);
            it->second = hash_pair;
        }
    }
    return NULL;
}

Ad_Object* Evaluator::EvalDefStatement(Ad_AST_Node* node, Environment& env) {
    Ad_AST_Def_Statement* def_statement = (Ad_AST_Def_Statement*) node;

    std::vector<Ad_AST_Node*> parameters = def_statement->parameters;
    std::vector<Ad_AST_Node*> default_params = def_statement->default_params;
    Ad_AST_Node* body = def_statement->body;

    Ad_AST_Identifier* ident = (Ad_AST_Identifier*) def_statement->name;
    Ad_Function_Object* func = new Ad_Function_Object(parameters, default_params, body, &env);
    func->is_async = def_statement->is_async;
    garbageCollector->addObject(func);
    env.Set(ident->value, func);
    return NULL; // this is correct, i don't want to print the function memory address on its definition statement
}

Ad_Object* Evaluator::EvalClassStatement(Ad_AST_Node* node, Environment& env) {
    Ad_AST_Class* class_node = (Ad_AST_Class*) node;
    Ad_Class_Object* klass_object = new Ad_Class_Object(class_node->name, class_node->methods, class_node->attributes, class_node);
    garbageCollector->addObject(klass_object);
    klass_object->inheritFrom = class_node->inheritFrom;
    Ad_AST_Identifier* klass_ident = (Ad_AST_Identifier*)(class_node->name);
    if ((IS_CONSOLE_RUN && env.isGlobalEnvironment) || env.isRunningImportCommand) {
        klass_object->attemptASTNodesDeletion = true;
    }
    if (env.isBootstrapEnvironment) {
        klass_object->attemptASTNodesDeletion = true;
    }
    std::string klass_name = klass_ident->value;
    env.Set(klass_name, klass_object);
    return NULL;
}

void Evaluator::updateInstanceWithInheritedClasses(Ad_Object* obj, Environment& env) {
    Ad_Class_Instance* adClassInstance = (Ad_Class_Instance*) obj;
    std::vector<Ad_AST_Node*> superKlasses = ((Ad_Class_Object*)adClassInstance->klass_object)->inheritFrom;
    for (int i = 0; i < superKlasses.size(); i++) {
        std::string identifier = superKlasses.at(i)->TokenLiteral();
        adClassInstance->inheritFrom.push_back(identifier);
        Environment *parentKlassEnv = newEnvironment();
        garbageCollector->addEnvironment(parentKlassEnv);
        Ad_Class_Object* parentAdClassObject = (Ad_Class_Object*) env.Get(identifier);

        for (std::vector<Ad_AST_Node*>::iterator it = parentAdClassObject->attributes.begin(); it != parentAdClassObject->attributes.end(); ++it) {
            Ad_AST_Node *node = *it;
            if (node->type == ST_ASSIGN_STATEMENT) {
                // this adds everything to main class
                Ad_AST_AssignStatement* assign_statement = (Ad_AST_AssignStatement*) node;
                adClassInstance->instance_environment->outer = resolveGlobalEnvironment(&env);
                Ad_Object* evaluated = Eval(assign_statement->value, *adClassInstance->instance_environment);
                Ad_AST_Identifier* assign_ident = (Ad_AST_Identifier*) assign_statement->name;
                std::string key = assign_ident->value;
                adClassInstance->instance_environment->setLocalParam(key, evaluated);

                // this adds everything to map of parent classes envs
                parentKlassEnv->setLocalParam(key, evaluated);
                adClassInstance->instance_environment->addSibling(identifier, parentKlassEnv);
            }
            if (node->type == ST_EXPRESSION_STATEMENT) {
                Ad_AST_ExpressionStatement * expression_statement = (Ad_AST_ExpressionStatement*) node;
                if (expression_statement->expression->type == ST_ASSIGN_STATEMENT) {
                    // this adds everything to main class
                    Ad_AST_AssignStatement* assign_statement = (Ad_AST_AssignStatement*) expression_statement->expression;
                    adClassInstance->instance_environment->outer = resolveGlobalEnvironment(&env);
                    Ad_Object* evaluated = Eval(assign_statement->value, *adClassInstance->instance_environment);
                    Ad_AST_Identifier* assign_ident = (Ad_AST_Identifier*) assign_statement->name;
                    std::string key = assign_ident->value;
                    adClassInstance->instance_environment->setLocalParam(key, evaluated);

                    // this adds everything to map of parent classes envs
                    parentKlassEnv->setLocalParam(key, evaluated);
                    adClassInstance->instance_environment->addSibling(identifier, parentKlassEnv);
                }
            }
        }
        std::vector<Ad_AST_Node*> methods = parentAdClassObject->methods;
        for (std::vector<Ad_AST_Node*>::iterator it = parentAdClassObject->methods.begin(); it != parentAdClassObject->methods.end(); ++it) {
            // this adds everything to main class
            Ad_AST_Def_Statement* def_stmt = (Ad_AST_Def_Statement*) *it;
            Ad_Function_Object* method_obj = new Ad_Function_Object(def_stmt->parameters, def_stmt->default_params, def_stmt->body, adClassInstance->instance_environment);
            method_obj->is_async = def_stmt->is_async;
            garbageCollector->addObject(method_obj);
            Ad_AST_Identifier* def_ident = (Ad_AST_Identifier*) def_stmt->name;
            adClassInstance->instance_environment->Set(def_ident->value, method_obj);

            // this adds everything to map of parent classes envs
            parentKlassEnv->Set(def_ident->value, method_obj);
            adClassInstance->instance_environment->addSibling(identifier, parentKlassEnv);
        }
    }
}

Ad_Object* Evaluator::EvalMemberAccess(Ad_AST_Node* node, Environment& env) { // TODO: cleanup aici si in acelsi loc la implementarea in java
    Ad_AST_MemberAccess* member_access = (Ad_AST_MemberAccess*) node;

    Ad_Object* evaluated = NULL;
    evaluated = EvalFileObjectMethod(node, member_access->arguments, env);
    //if (evaluated != NULL && evaluated == &NULLOBJECT) return NULL;
    if (evaluated != NULL) return evaluated;

    evaluated = evalSocketObjectMethod(node, member_access->arguments, env);
    if (evaluated != NULL && evaluated == &NULLOBJECT) return NULL;
    if (evaluated != NULL) return evaluated;

    evaluated = evalThreadObjectMethod(node, member_access->arguments, env);
    if (evaluated != NULL && evaluated == &NULLOBJECT) return NULL;
    if (evaluated != NULL) return evaluated;

    if (member_access->owner->type == ST_THIS_EXPRESSION) {
        if (member_access->is_method) {
            Ad_Object* klass_method = env.Get(((Ad_AST_Identifier*)member_access->member)->value);
            std::vector<Ad_Object*> args_objs = EvalExpressions(member_access->arguments, env);
            if (args_objs.size() == 1 && IsError(args_objs[0])) {
                return args_objs[0];
            }
            std::unordered_map<std::string, Ad_Object*> kw_objs;
            for (int i = 0; i < member_access->kw_args.size(); i++) {
                Ad_AST_AssignStatement *assignStatement = (Ad_AST_AssignStatement*) member_access->kw_args.at(i);
                kw_objs.insert(std::pair(assignStatement->name->TokenLiteral(), Eval(assignStatement->value, env)));
                //std::cout << assignStatement->name->TokenLiteral() << "\n";
            }
            //std::cout << "aaa:" << ((Ad_Function_Object*)klass_method)->default_params.size() << "\n";
            return ApplyMethod(klass_method, args_objs, kw_objs, env);
        } else {
            evaluated = Eval(member_access->member, *env.outer);
        }
        return evaluated;
    } else if (member_access->owner->type == ST_SUPER_EXPRESSION) {
        if (member_access->is_method) {
            std::vector<Ad_Object*> args_objs = EvalExpressions(member_access->arguments, env);
            if (args_objs.size() == 1 && IsError(args_objs[0])) {
                return args_objs[0];
            }
            std::unordered_map<std::string, Ad_Object*> kw_objs;
            for (int i = 0; i < member_access->kw_args.size(); i++) {
                Ad_AST_AssignStatement *assignStatement = (Ad_AST_AssignStatement*) member_access->kw_args.at(i);
                kw_objs.insert(std::pair(assignStatement->name->TokenLiteral(), Eval(assignStatement->value, env)));
            }
            Ad_AST_Super_Expression *superExpression = (Ad_AST_Super_Expression*) member_access->owner;
            Environment *parentKlassEnv = env.outer->getSibling(superExpression->target->TokenLiteral());
            Ad_AST_Identifier *member = (Ad_AST_Identifier*) member_access->member;
            Ad_Function_Object *parentMethod = (Ad_Function_Object*) parentKlassEnv->Get(member->value);
            Ad_Object *result = ApplyMethod(parentMethod, args_objs, kw_objs, *env.outer);
            return result;
        } else {
            Ad_AST_Super_Expression *superExpression = (Ad_AST_Super_Expression*) member_access->owner;
            Environment *parentKlassEnv = env.outer->getSibling(superExpression->target->TokenLiteral());
            Ad_AST_Identifier *member = (Ad_AST_Identifier*) member_access->member;
            Ad_Object *result = Eval(member, *parentKlassEnv);
            return result;
        }
    } else {
        if (member_access->is_method) {
            if (member_access->owner->type == ST_MEMBER_ACCESS) {
                return evalRecursiveMemberAccessCall(member_access, env);
            }
            if (member_access->owner->type == ST_CALL_EXPRESSION) {
                return evalRecursiveMemberAccessCall(member_access, env);
            }
            if (member_access->owner->type == ST_INDEX_EXPRESSION) {
                // Thread/socket owners are handled above via evalThreadObjectMethod /
                // evalSocketObjectMethod. Instance methods on list elements go through
                // recursive member access.
                return evalRecursiveMemberAccessCall(member_access, env);
            }
            if (member_access->owner->type != ST_IDENTIFIER) {
                Ad_Error_Object *obj = new Ad_Error_Object("unsupported method call owner");
                garbageCollector->addObject(obj);
                return obj;
            }
            Ad_AST_Identifier* owner = (Ad_AST_Identifier*) member_access->owner;
            Ad_AST_Identifier* member = (Ad_AST_Identifier*) member_access->member;
            Ad_Object* target = env.Get(owner->value);
            if (target->type == OBJ_INSTANCE) {
                Ad_Class_Instance* klass_instance = (Ad_Class_Instance*) env.Get(owner->value);

                if (klass_instance == NULL) {
                    return NULL;
                }

                Environment* klass_environment = klass_instance->instance_environment;
                Environment* global = resolveGlobalEnvironment(&env);
                if (global != NULL && global->isGlobalEnvironment) {
                    klass_environment->outer = global;
                }

                Ad_Object* klass_method = klass_instance->instance_environment->lookupOnlyInStore(member->value);
                if (klass_method == NULL) {
                    //return &NULLOBJECT;
                    Ad_Error_Object *obj = new Ad_Error_Object("method " + member->value + " not found in class " + ((Ad_Class_Object*) klass_instance->klass_object)->name->TokenLiteral());
                    garbageCollector->addObject(obj);
                    return obj;
                }
                std::vector<Ad_Object*> args_objs = EvalExpressions(member_access->arguments, env);
                if (args_objs.size() == 1 && IsError(args_objs[0])) {
                    return args_objs[0];
                }

                std::unordered_map<std::string, Ad_Object*> kw_objs;
                for (int i = 0; i < member_access->kw_args.size(); i++) {
                    Ad_AST_AssignStatement *assignStatement = (Ad_AST_AssignStatement*) member_access->kw_args.at(i);
                    kw_objs.insert(std::pair(assignStatement->name->TokenLiteral(), Eval(assignStatement->value, env)));
                }

                // Stored callbacks from another instance (e.g. Route.handler = controller.home)
                // keep that instance env on the function object — prefer it over the property owner.
                // Dynamically assigned func()/method() literals capture a non-instance env and must
                // run with the property owner's instance env so `this` / fields resolve correctly.
                Ad_Object* result = NULL;
                if (klass_method->type == OBJ_FUNCTION) {
                    Ad_Function_Object* func_obj = (Ad_Function_Object*) klass_method;
                    if (func_obj->env != NULL && func_obj->env->isInstanceEnvironment &&
                        func_obj->env != klass_environment) {
                        result = ApplyMethod(klass_method, args_objs, kw_objs, *func_obj->env);
                    } else {
                        result = ApplyMethod(klass_method, args_objs, kw_objs, *klass_environment);
                    }
                } else {
                    result = ApplyMethod(klass_method, args_objs, kw_objs, *klass_environment);
                }
                return result;
            } else {
                std::vector<Ad_Object*> args_objs = EvalExpressions(member_access->arguments, env);
                Ad_Object* result = dispatchMemberAccessPerObjectType(target, member, args_objs, garbageCollector);
                garbageCollector->addObject(result);
                return result;
            }
        } else {
            if (member_access->owner->type == ST_IDENTIFIER) {
                Ad_AST_Identifier* owner = (Ad_AST_Identifier*) member_access->owner;
                Ad_AST_Identifier* member = (Ad_AST_Identifier*) member_access->member;
                Ad_Class_Instance* klass_instance = (Ad_Class_Instance*) env.Get(owner->value);
                Environment* klass_environment = klass_instance->instance_environment;
                // Field get must not null instance.outer (races with concurrent method calls).
                // Only look at the instance store so globals are not mistaken for fields.
                Ad_Object* result = klass_environment->lookupOnlyInStore(member->value);
                return result;
            }
            if (member_access->owner->type == ST_MEMBER_ACCESS) {
                return evalRecursiveMemberAccessCall(member_access, env);
            }
            if (member_access->owner->type == ST_CALL_EXPRESSION) {
                return evalRecursiveMemberAccessCall(member_access, env);
            }
        }
    }
    return NULL;
}

Ad_Object* Evaluator::evalRecursiveMemberAccessCall(Ad_AST_Node* node, Environment& env) {
    // TODO: recursive member access assign statement should work this way also, not only retrievals
    // TODO: add index expression as initial member access handler
    std::vector<Ad_AST_MemberAccess*> chainedMemberAccesses;
    while (node->type == ST_MEMBER_ACCESS) {
        chainedMemberAccesses.push_back((Ad_AST_MemberAccess*) node);
        node = ((Ad_AST_MemberAccess*) node)->owner;
    }

    Environment *currentEnvironment = &env; // super tare, daca fac currentEnv = env atunci cand metoda ajunge la final currentEnv(care e pe stack) face ::~Environment() de unde rezulta un seg fault cand &env face la randul lui ::~Environment()

    // initialize env
    Ad_AST_Node* initialMemberAccess = chainedMemberAccesses.at(0);
    while(initialMemberAccess->type == ST_MEMBER_ACCESS) {
        initialMemberAccess = ((Ad_AST_MemberAccess*) initialMemberAccess)->owner;
    }

    if (initialMemberAccess->type == ST_CALL_EXPRESSION) {
        Ad_Object* obj = Eval(initialMemberAccess, *currentEnvironment);
        if (obj->type == OBJ_INSTANCE) {
            currentEnvironment = ((Ad_Class_Instance*) obj)->instance_environment;
            currentEnvironment->SetOuterEnvironment(resolveGlobalEnvironment(&env));
        }
    }

    if (initialMemberAccess->type == ST_IDENTIFIER) {
        Ad_Object* obj = Eval(initialMemberAccess, *currentEnvironment);
        if (obj->type == OBJ_INSTANCE) {
            currentEnvironment = ((Ad_Class_Instance*) obj)->instance_environment;
            currentEnvironment->SetOuterEnvironment(resolveGlobalEnvironment(&env));
        }
    }

    if (initialMemberAccess->type == ST_INDEX_EXPRESSION) {
        Ad_Object* obj = Eval(initialMemberAccess, *currentEnvironment);
        if (obj->type == OBJ_INSTANCE) {
            currentEnvironment = ((Ad_Class_Instance*) obj)->instance_environment;
            currentEnvironment->SetOuterEnvironment(resolveGlobalEnvironment(&env));
        }
    }
    // end initialize env

    Ad_Object_Type *previousMemberType = NULL;
    for (int i = chainedMemberAccesses.size() - 1; i >= 0; i--) {
        Ad_AST_MemberAccess* currentMemberAccess = (Ad_AST_MemberAccess*) chainedMemberAccesses.at(i);
        if (currentMemberAccess->is_method) {
            // am de a face cu un call
			if (previousMemberType != NULL && *previousMemberType == OBJ_LIST) {
				// TODO: maybe add some logic here for primitive data types
				if (currentMemberAccess->member->TokenLiteral() == "size") {
					// TODO: maybe like this, but it needs to preserve recursive access
					Ad_AST_Node* owner = currentMemberAccess->owner;
					Ad_AST_MemberAccess* ownerMemberAccess = (Ad_AST_MemberAccess*) owner;
					Ad_Object* obj = Eval(ownerMemberAccess->member, *currentEnvironment);
					Ad_List_Object* listObject = (Ad_List_Object*) obj;
					return ad_make_integer(garbageCollector, listObject->elements.size());
				}
			}

            Ad_Object* obj = Eval(currentMemberAccess->member, *currentEnvironment);
            previousMemberType = &obj->type;
            if (obj->type == OBJ_FUNCTION) {
                std::vector<Ad_Object*> args_objs = EvalExpressions(currentMemberAccess->arguments, env);
                std::unordered_map<std::string, Ad_Object*> kw_objs;
                for (int i = 0; i < currentMemberAccess->kw_args.size(); i++) {
                    Ad_AST_AssignStatement *assignStatement = (Ad_AST_AssignStatement*) currentMemberAccess->kw_args.at(i);
                    kw_objs.insert(std::pair(assignStatement->name->TokenLiteral(), Eval(assignStatement->value, env)));
                }
                Ad_Object* obj2 = ApplyMethod(obj, args_objs, kw_objs, *(((Ad_Function_Object*) obj)->env));

                if (i == 0) {
                    return obj2;
                }
                if (obj2->type == OBJ_INSTANCE) {
                    currentEnvironment = ((Ad_Class_Instance*) obj2)->instance_environment;
                    currentEnvironment->SetOuterEnvironment(resolveGlobalEnvironment(&env));
                }
            }
        } else {
            // am de a face cu un identificator
			if (previousMemberType != NULL && *previousMemberType == OBJ_LIST) {
				// TODO: maybe add some logic here for primitive data types
			}

            Ad_Object* obj = Eval(currentMemberAccess->member, *currentEnvironment);
            previousMemberType = &obj->type;

            if (i == 0) {
                return obj;
            }

            if (obj->type == OBJ_INSTANCE) {
                currentEnvironment = ((Ad_Class_Instance*) obj)->instance_environment;
                currentEnvironment->SetOuterEnvironment(resolveGlobalEnvironment(&env));
            }
        }
    }
    // daca am ajuns aici atunci nu cred ca e ok
    return NULL;
}

Ad_Object* Evaluator::recursiveMemberAccessAssign(Ad_AST_Node *node, Environment *env) {
    // TODO: clean this up, and the other recursive access method, this needs consolidated, and more elegant
    // TODO: add index expression as initial member access handler
    Ad_AST_AssignStatement *assignStatement = (Ad_AST_AssignStatement*) node;
    Ad_AST_MemberAccess *memberAccess = (Ad_AST_MemberAccess*) assignStatement->name;
    std::vector<Ad_AST_MemberAccess*> chainedMemberAccesses;
    // aici ceva trebuie facut diferit pentru ca *node pointeaza catre assign statement, nu catre un member access
    Ad_AST_Node *memberAccessNode = (Ad_AST_MemberAccess*) assignStatement->name;
    while (memberAccessNode->type == ST_MEMBER_ACCESS) {
        chainedMemberAccesses.push_back((Ad_AST_MemberAccess*) memberAccessNode);
        memberAccessNode = ((Ad_AST_MemberAccess*) memberAccessNode)->owner;
    }

    Environment *currentEnvironment = env; // super tare, daca fac currentEnv = env atunci cand metoda ajunge la final currentEnv(care e pe stack) face ::~Environment() de unde rezulta un seg fault cand &env face la randul lui ::~Environment()

    // initialize env
    Ad_AST_Node* initialMemberAccess = chainedMemberAccesses.at(0);
    while(initialMemberAccess->type == ST_MEMBER_ACCESS) {
        initialMemberAccess = ((Ad_AST_MemberAccess*) initialMemberAccess)->owner;
    }

    if (initialMemberAccess->type == ST_CALL_EXPRESSION) {
        Ad_Object* obj = Eval(initialMemberAccess, *currentEnvironment);
        if (obj->type == OBJ_INSTANCE) {
            currentEnvironment = ((Ad_Class_Instance*) obj)->instance_environment;
            currentEnvironment->SetOuterEnvironment(resolveGlobalEnvironment(env));
        }
    }

    if (initialMemberAccess->type == ST_IDENTIFIER) {
        Ad_Object* obj = Eval(initialMemberAccess, *currentEnvironment);
        if (obj->type == OBJ_INSTANCE) {
            currentEnvironment = ((Ad_Class_Instance*) obj)->instance_environment;
            currentEnvironment->SetOuterEnvironment(resolveGlobalEnvironment(env));
        }
    }

    if (initialMemberAccess->type == ST_IDENTIFIER) {
        Ad_Object* obj = Eval(initialMemberAccess, *currentEnvironment);
        if (obj->type == OBJ_INSTANCE) {
            currentEnvironment = ((Ad_Class_Instance*) obj)->instance_environment;
            currentEnvironment->SetOuterEnvironment(resolveGlobalEnvironment(env));
        }
    }
    // end initialize env

    for (int i = chainedMemberAccesses.size() - 1; i >= 0; i--) {
        Ad_AST_MemberAccess* currentMemberAccess = (Ad_AST_MemberAccess*) chainedMemberAccesses.at(i);
        if (currentMemberAccess->is_method) {
            // am de a face cu un call
            Ad_Object* obj = Eval(currentMemberAccess->member, *currentEnvironment);
            if (obj->type == OBJ_FUNCTION) {
                std::vector<Ad_Object*> args_objs = EvalExpressions(currentMemberAccess->arguments, *env);
                std::unordered_map<std::string, Ad_Object*> kw_objs;
                for (int i = 0; i < currentMemberAccess->kw_args.size(); i++) {
                    Ad_AST_AssignStatement *assignStatement = (Ad_AST_AssignStatement*) currentMemberAccess->kw_args.at(i);
                    kw_objs.insert(std::pair(assignStatement->name->TokenLiteral(), Eval(assignStatement->value, *env)));
                }
                Ad_Object* obj2 = ApplyMethod(obj, args_objs, kw_objs, *(((Ad_Function_Object*) obj)->env));

                if (i == 0) {
                    //return obj2;
                }
                if (obj2->type == OBJ_INSTANCE) {
                    currentEnvironment = ((Ad_Class_Instance*) obj2)->instance_environment;
                    currentEnvironment->SetOuterEnvironment(resolveGlobalEnvironment(env));
                }
            }
        } else {
            // am de a face cu un identificator
            Ad_Object* obj = Eval(currentMemberAccess->member, *currentEnvironment);

            if (i == 0) {
                //return obj;
            }

            if (obj->type == OBJ_INSTANCE) {
                currentEnvironment = ((Ad_Class_Instance*) obj)->instance_environment;
                currentEnvironment->SetOuterEnvironment(resolveGlobalEnvironment(env));
            }
        }
    }

    Ad_Object *obj = Eval(assignStatement->value, *env);
    Ad_AST_Identifier *identifier = (Ad_AST_Identifier*) memberAccess->member;
    currentEnvironment->Set(identifier->value, obj);

    return NULL;
}

Ad_Object* Evaluator::EvalFileObjectMethod(Ad_AST_Node* node, std::vector<Ad_AST_Node*> args, Environment& env) {
    // TODO: implement this
    Ad_AST_MemberAccess* member_access = (Ad_AST_MemberAccess*) node;
    if (member_access->owner->type != ST_IDENTIFIER) {
        return NULL;
    }
    Ad_AST_Identifier* owner_ident = (Ad_AST_Identifier*) member_access->owner;
    Ad_Object* owner_obj_raw = env.Get(owner_ident->value);
    if (owner_obj_raw == NULL) return NULL;
    if (owner_obj_raw->type == OBJ_FILE) {
        Ad_File_Object* owner = (Ad_File_Object*) owner_obj_raw;
        std::string method_name = ((Ad_AST_Identifier*) member_access->member)->value;
        if (method_name == "read") {
            if (owner->_operator == "r") {
                std::string data = read_file_content(owner->filename);
                Ad_String_Object* result = new Ad_String_Object(data);
                garbageCollector->addObject(result);
                return result;
            }
        }
        if (method_name == "write") {
            if (owner->_operator.find("w") != std::string::npos) {
                std::vector<Ad_Object*> args_objs = EvalExpressions(member_access->arguments, env);
                write_file_content(owner->filename, args_objs[0]->repr());
                return &NULLOBJECT;
            } else if (owner->_operator.find("a") != std::string::npos) {
                std::vector<Ad_Object*> args_objs = EvalExpressions(member_access->arguments, env);
                append_file_content(owner->filename, args_objs[0]->repr());
                return &NULLOBJECT;
            }
        }
    }
    return NULL;
}

Ad_Object* Evaluator::evalSocketObjectMethod(Ad_AST_Node* node, std::vector<Ad_AST_Node*> args, Environment& env) {
    Ad_AST_MemberAccess* member_access = (Ad_AST_MemberAccess*) node;
    if (member_access->owner->type != ST_IDENTIFIER) {
        return NULL;
    }
    Ad_AST_Identifier* owner_ident = (Ad_AST_Identifier*) member_access->owner;
    Ad_AST_Identifier* member_ident = (Ad_AST_Identifier*) member_access->member;
    Ad_Object* owner_obj_raw = env.Get(owner_ident->value);
    if (owner_obj_raw == NULL) {
        return NULL;
    }
    if (owner_obj_raw->type == OBJ_SOCKET) {
        if (member_access->is_method) {
            if (member_ident->value == "create_server") {
                create_server(owner_obj_raw);
            }
            else if (member_ident->value == "create_client") {
                //create_client(owner_obj_raw);
                create_client2(owner_obj_raw);
            }
            else if (member_ident->value == "accept") {
                Ad_Object* result = accept_socket(owner_obj_raw);
                garbageCollector->addObject(result);
                return result;
            }
            else if (member_ident->value == "send") {
                std::vector<Ad_Object*> args_obj = EvalExpressions(args, env);
                send_socket(owner_obj_raw, args_obj.at(0));
            }
            else if (member_ident->value == "read") {
                Ad_Object* result = read_socket(owner_obj_raw);
                garbageCollector->addObject(result);
                return result;
            }
            else if (member_ident->value == "readHTTP") {
                Ad_Object* result = readHTTP(owner_obj_raw);
                garbageCollector->addObject(result);
                return result;
            }
            else if (member_ident->value == "sendAndReadBackHTTP") {
                std::vector<Ad_Object*> args_obj = EvalExpressions(args, env);
                Ad_Object* result = sendAndReadBackHTTP(owner_obj_raw, args_obj.at(0));
                garbageCollector->addObject(result);
                return result;
            }
            else if (member_ident->value == "sendAndReadBackHTTPS") {
                std::vector<Ad_Object*> args_obj = EvalExpressions(args, env);
                Ad_Object* result = sendAndReadBackHTTPS(owner_obj_raw, args_obj.at(0));
                garbageCollector->addObject(result);
                return result;
            }
            else if (member_ident->value == "close") {
                close_socket(owner_obj_raw);
            } else {
                std::cout << "[ Ad ][ sock ] unknown method called on sock object\n";
            }
        } else {
            std::cout << "[ Ad ][ sock ] tried to retrieve field of primitive thread object\n";
            //...
        }
        return &NULLOBJECT;
    }
    return NULL;
}

Ad_Object* Evaluator::evalThreadObjectMethod(Ad_AST_Node* node, std::vector<Ad_AST_Node*> args, Environment& env) {
    Ad_AST_MemberAccess* member_access = (Ad_AST_MemberAccess*) node;
    Ad_AST_Identifier* member_ident = (Ad_AST_Identifier*) member_access->member;
    Ad_Object* owner_obj_raw = NULL;
    if (member_access->owner->type == ST_IDENTIFIER) {
        Ad_AST_Identifier* owner_ident = (Ad_AST_Identifier*) member_access->owner;
        owner_obj_raw = env.Get(owner_ident->value);
    } else if (member_access->owner->type == ST_INDEX_EXPRESSION ||
               member_access->owner->type == ST_MEMBER_ACCESS ||
               member_access->owner->type == ST_CALL_EXPRESSION) {
        // e.g. workers[i].await() — do not Eval super/this/other special owners here
        owner_obj_raw = Eval(member_access->owner, env);
    } else {
        return NULL;
    }
    if (owner_obj_raw == NULL) {
        return NULL;
    }
    if (owner_obj_raw->type == OBJ_THREAD) {
        if (member_access->is_method) {
            if (member_ident->value == "callback" || member_ident->value == "execute") {
                // add reference to function object
                std::vector<Ad_Object*> args_obj = EvalExpressions(args, env);
                thread_callback(owner_obj_raw, args_obj);
            }
            if (member_ident->value == "runAsync" || member_ident->value == "start") {
                // create socket and detach
                thread_async_run(owner_obj_raw, garbageCollector, env);
            }
            if (member_ident->value == "runBlocking" || member_ident->value == "join") {
                // create socket and join
                thread_blocking_run(owner_obj_raw, garbageCollector, env);
            }
            if (member_ident->value == "await") {
                thread_await(owner_obj_raw, garbageCollector, env);
                Ad_Thread_Object* thread_object = (Ad_Thread_Object*) owner_obj_raw;
                if (thread_object->result == NULL) {
                    return &NULLOBJECT;
                }
                return thread_object->result;
            }
        } else {
            //...
        }
        return &NULLOBJECT;
    }
    return NULL;
}

Ad_Object* Evaluator::EvalPrefixIncrement(Ad_AST_Node* node, Environment& env) {
    Ad_AST_PrefixIncrement* prefix_increment = (Ad_AST_PrefixIncrement*) node;
    if (prefix_increment->name != NULL && prefix_increment->name->type == ST_INDEX_EXPRESSION) {
        Ad_AST_IndexExpression *indexExpression = (Ad_AST_IndexExpression*) (prefix_increment->name);
        Ad_Object *old_obj = evalIndexExpression(indexExpression, &env);
        int value = ((Ad_Integer_Object*) old_obj)->value;
        if ("++" == prefix_increment->_operator  || "--" == prefix_increment->_operator) {
            Ad_Integer_Object *new_obj;
            int result_value;
            if ("++" == prefix_increment->_operator) {
                new_obj = ad_make_integer(garbageCollector, value + 1);
                result_value = value + 1;
            } else {
                new_obj = ad_make_integer(garbageCollector, value - 1);
                result_value = value - 1;
            }
            Ad_AST_Node *left = indexExpression->left;
            Ad_AST_Node *index = indexExpression->index;
            Ad_Object *left_obj = Eval(left, env);
            Ad_Object *index_obj = Eval(index, env);
            if (left_obj->type == OBJ_LIST) {
                int i = ((Ad_Integer_Object*) index_obj)->value;
                Ad_List_Object *target = (Ad_List_Object*) left_obj;
                target->elements[i] = new_obj;
                Ad_Integer_Object *returned_obj = ad_make_integer(garbageCollector, result_value);
                return returned_obj;
            }
            if (left_obj->type == OBJ_HASH) {
                std::hash<std::string> hash_string;
                Ad_Hash_Object *target = (Ad_Hash_Object*) left_obj;

                HashPair hash_pair(index_obj, new_obj);
                std::string hash = std::to_string(hash_string(index_obj->Hash()));

                std::unordered_map<std::string, HashPair>::iterator it = target->pairs.find(hash);

                if (it == target->pairs.end()) {
                    target->pairs.insert(std::make_pair(hash, hash_pair));
                } else {
                    HashPair old_hash_pair = it->second;
                    it->second = hash_pair;
                }

                Ad_Integer_Object *returned_obj = ad_make_integer(garbageCollector, result_value);
                return returned_obj;
            }
        }
        return &NULLOBJECT;
    }
    Ad_AST_Identifier* ident = (Ad_AST_Identifier*) prefix_increment->name;
    Ad_Object* old_obj = env.Get(ident->value);
    if (old_obj->Type() == OBJ_INT) {
        if (prefix_increment->_operator == "++") {
            int value = ((Ad_Integer_Object *) old_obj)->value;
            Ad_Integer_Object *new_obj = ad_make_integer(garbageCollector, value + 1);
            env.Set(ident->value, new_obj);
            Ad_Integer_Object *result = ad_make_integer(garbageCollector, value + 1);
            return result;
        }
        if (prefix_increment->_operator == "--") {
            int value = ((Ad_Integer_Object *) old_obj)->value;
            Ad_Integer_Object *new_obj = ad_make_integer(garbageCollector, value - 1);
            env.Set(ident->value, new_obj);
            Ad_Integer_Object *result = ad_make_integer(garbageCollector, value - 1);
            return result;
        }
    }
    return &NULLOBJECT;
}

Ad_Object* Evaluator::EvalPostfixIncrement(Ad_AST_Node* node, Environment& env) {
    //executionTimeProfiling.start("EvalPostfixIncrement");
    Ad_AST_PostfixIncrement *expr = (Ad_AST_PostfixIncrement*) node;
    if (expr->name->type == ST_INDEX_EXPRESSION) {
        Ad_AST_IndexExpression *indexExpression = (Ad_AST_IndexExpression*) (expr->name);
        Ad_Object *old_obj = evalIndexExpression(indexExpression, &env);
        int value = ((Ad_Integer_Object*) old_obj)->value;
        if ("++" == expr->_operator  || "--" == expr->_operator) {
            Ad_Integer_Object *new_obj;
            if ("++" == expr->_operator) {
                new_obj = ad_make_integer(garbageCollector, value + 1);
            } else {
                new_obj = ad_make_integer(garbageCollector, value - 1);
            }
            Ad_AST_Node *left = indexExpression->left;
            Ad_AST_Node *index = indexExpression->index;
            Ad_Object *left_obj = Eval(left, env);
            Ad_Object *index_obj = Eval(index, env);
            if (left_obj->type == OBJ_LIST) {
                int i = ((Ad_Integer_Object*) index_obj)->value;
                Ad_List_Object *target = (Ad_List_Object*) left_obj;
                target->elements[i] = new_obj;
                Ad_Integer_Object *returned_obj = ad_make_integer(garbageCollector, value);
                //executionTimeProfiling.stop("EvalPostfixIncrement");
                return returned_obj;
            }
            if (left_obj->type == OBJ_HASH) {
                std::hash<std::string> hash_string;
                Ad_Hash_Object *target = (Ad_Hash_Object*) left_obj;

                HashPair hash_pair(index_obj, new_obj);
                std::string hash = std::to_string(hash_string(index_obj->Hash()));

                std::unordered_map<std::string, HashPair>::iterator it = target->pairs.find(hash);

                if (it == target->pairs.end()) {
                    target->pairs.insert(std::make_pair(hash, hash_pair));
                } else {
                    HashPair old_hash_pair = it->second;
                    it->second = hash_pair;
                }

                Ad_Integer_Object *returned_obj = ad_make_integer(garbageCollector, value);
                //executionTimeProfiling.stop("EvalPostfixIncrement");
                return returned_obj;
            }
        }
    }
    Ad_AST_Identifier* ident = (Ad_AST_Identifier*) expr->name;
    Ad_Object* old_obj = env.Get(ident->value);
    if (old_obj->Type() == OBJ_INT) {
        int value = ((Ad_Integer_Object*) old_obj)->value;
        if ("++" == expr->_operator) {
            //executionTimeProfiling.start("new Ad_Integer_Object");
            Ad_Integer_Object *result = ad_make_integer(garbageCollector, value);
            //executionTimeProfiling.stop("new Ad_Integer_Object");
            //executionTimeProfiling.start("garbageCollector->addObject");
            //executionTimeProfiling.stop("garbageCollector->addObject");
            //((Ad_Integer_Object*) old_obj)->value++;
            Ad_Integer_Object *new_obj = ad_make_integer(garbageCollector, ((Ad_Integer_Object*) old_obj)->value + 1);
            env.Set(ident->value, new_obj);
            //executionTimeProfiling.stop("EvalPostfixIncrement");
            return result;
        }
        if ("--" == expr->_operator) {
            Ad_Integer_Object *result = ad_make_integer(garbageCollector, value);
            //((Ad_Integer_Object*) old_obj)->value--;
            Ad_Integer_Object *new_obj = ad_make_integer(garbageCollector, ((Ad_Integer_Object*) old_obj)->value - 1);
            env.Set(ident->value, new_obj);
            //executionTimeProfiling.stop("EvalPostfixIncrement");
            return result;
        }
    }

    //executionTimeProfiling.stop("EvalPostfixIncrement");
    return &NULLOBJECT;
}

Ad_Object* Evaluator::EvalForExpression(Ad_AST_Node* node, Environment& env) {
    Ad_AST_ForExprssion* expr = (Ad_AST_ForExprssion*) node;
    Ad_Object* initialization = Eval(expr->initialization, env);
    Ad_Object* condition = Eval(expr->condition, env);
    while (IsTruthy(condition)) {
        ad_task_checkpoint();
        Ad_Object* result = Eval(expr->body, env);
        if (result != NULL && result->Type() == OBJ_SIGNAL) return result;
        if (result != NULL && result->Type() == OBJ_RETURN_VALUE) return result;
        if (result != NULL && result->Type() == OBJ_BREAK) {
            // TODO: mark and sweep cleanup
            //free_Ad_Object_memory(result);
            return NULL;
        }
        if (result != NULL && result->Type() == OBJ_CONTINUE) {
            // TODO: mark and sweep cleanup
            //free_Ad_Object_memory(result);
        }
        Ad_Object* step = Eval(expr->step, env);
        // TODO: mark and sweep cleanup
        //free_Ad_Object_memory(step);
        condition = Eval(expr->condition, env);
    }
    return NULL;
}

Ad_Object* Evaluator::EvalBreakStatement(Ad_AST_Node* node, Environment& env) {
    Ad_Break_Object *result = new Ad_Break_Object();
    garbageCollector->addObject(result);
    return result;
}

Ad_Object* Evaluator::EvalContinueStatement(Ad_AST_Node* node, Environment& env) {
    Ad_Continue_Object *result = new Ad_Continue_Object();
    garbageCollector->addObject(result);
    return result;
}

Ad_Object* Evaluator::evalCallExpression(Ad_AST_Node* node, Environment *env) {
    Ad_AST_CallExpression *callExpression = (Ad_AST_CallExpression*) node;
    Ad_Object* func = Eval(callExpression->function, *env);
    if (IsError(func)) return func;
    if (func->type == OBJ_NULL) {
        // function was not found
        Ad_Error_Object *result = new Ad_Error_Object("function " + ((Ad_AST_Identifier*)callExpression->function)->value + " not found.");
        garbageCollector->addObject(result);
        return result;
    }
    std::vector<Ad_Object*> args_objs;
    for (size_t i = 0; i < callExpression->arguments.size(); ++i) {
        try {
            Ad_Object* evaluated = Eval(callExpression->arguments[i], *env);
            if (IsError(evaluated)) {
                return evaluated;
            }
            args_objs.push_back(evaluated);
        } catch (AdSuspendRequest& sr) {
            auto prev = std::move(sr.resume_cont);
            Ad_Object* func_c = func;
            std::vector<Ad_Object*> args_so_far = args_objs;
            Ad_AST_CallExpression* call = callExpression;
            size_t arg_i = i;
            Environment* env_c = env;
            sr.resume_cont = [prev = std::move(prev), func_c, args_so_far, call, arg_i, env_c](Ad_Object* rv) mutable {
                Evaluator* ev = g_tls_evaluator;
                args_so_far.push_back(prev ? prev(rv) : rv);
                for (size_t j = arg_i + 1; j < call->arguments.size(); ++j) {
                    try {
                        Ad_Object* nxt = ev->Eval(call->arguments[j], *env_c);
                        if (ev->IsError(nxt)) {
                            return nxt;
                        }
                        args_so_far.push_back(nxt);
                    } catch (AdSuspendRequest& sr2) {
                        auto prev2 = std::move(sr2.resume_cont);
                        Ad_Object* func2 = func_c;
                        std::vector<Ad_Object*> args2 = args_so_far;
                        Ad_AST_CallExpression* call2 = call;
                        size_t arg_j = j;
                        Environment* env2 = env_c;
                        sr2.resume_cont = [prev2 = std::move(prev2), func2, args2, call2, arg_j, env2](Ad_Object* rv2) mutable {
                            Evaluator* ev2 = g_tls_evaluator;
                            args2.push_back(prev2 ? prev2(rv2) : rv2);
                            for (size_t k = arg_j + 1; k < call2->arguments.size(); ++k) {
                                Ad_Object* nxt2 = ev2->Eval(call2->arguments[k], *env2);
                                if (ev2->IsError(nxt2)) {
                                    return nxt2;
                                }
                                args2.push_back(nxt2);
                            }
                            std::unordered_map<std::string, Ad_Object*> kw;
                            for (int ki = 0; ki < static_cast<int>(call2->kw_args.size()); ++ki) {
                                Ad_AST_AssignStatement* assignStatement = (Ad_AST_AssignStatement*)call2->kw_args.at(ki);
                                kw.insert(std::pair<std::string, Ad_Object*>(
                                    assignStatement->name->TokenLiteral(), ev2->Eval(assignStatement->value, *env2)));
                            }
                            return ev2->ApplyFunction(func2, args2, kw, *env2);
                        };
                        throw;
                    }
                }
                std::unordered_map<std::string, Ad_Object*> kw;
                for (int ki = 0; ki < static_cast<int>(call->kw_args.size()); ++ki) {
                    Ad_AST_AssignStatement* assignStatement = (Ad_AST_AssignStatement*)call->kw_args.at(ki);
                    kw.insert(std::pair<std::string, Ad_Object*>(
                        assignStatement->name->TokenLiteral(), ev->Eval(assignStatement->value, *env_c)));
                }
                return ev->ApplyFunction(func_c, args_so_far, kw, *env_c);
            };
            throw;
        }
    }
    std::unordered_map<std::string, Ad_Object*> kw_args;
    for (int i = 0; i < callExpression->kw_args.size(); i++) {
        Ad_AST_AssignStatement *assignStatement = (Ad_AST_AssignStatement*) callExpression->kw_args.at(i);
        kw_args.insert(std::pair(assignStatement->name->TokenLiteral(), Eval(assignStatement->value, *env)));
        //kw_args[assignStatement->name->TokenLiteral()] = Eval(assignStatement->value, *env);
    }
    Ad_Object* result = ApplyFunction(func, args_objs, kw_args, *env);
    //GarbageCollectEnvironments(); // this also doesn't work, i need to document why, why is this not working?!?
    //Ad_DECREF(((Ad_Function_Object*)func)->env);
    garbageCollector->consumeScheduledDECREFEnvironments();
    return result;
}

Ad_Object* Evaluator::EvalNullExpression(Ad_AST_Node* node, Environment& env) {
    return &NULLOBJECT;
}

Ad_Object* Evaluator::EvalFloatExpression(Ad_AST_Node* node, Environment& env) {
    Ad_Float_Object* obj = new Ad_Float_Object();
    garbageCollector->addObject(obj);
    obj->value = ((Ad_AST_Float*) node)->value;
    return obj;
}

Ad_Object* Evaluator::evalThisExpression(Ad_AST_Node* node, Environment *env) {
    if (env->isInstanceEnvironment) {
        return env->owningInstanceEnvironment;
    }
    if (env->outer->isInstanceEnvironment) {
        return env->outer->owningInstanceEnvironment;
    }
    return NULL;
}

static Ad_Object* applyPlusMinusEqualsInPlace(Ad_Object* obj, Ad_Object* step_obj, const std::string& op, GarbageCollector* gc) {
    if (obj == NULL || step_obj == NULL) {
        return nullptr;
    }
    if (op == "+=") {
        if (obj->type == OBJ_INT && step_obj->type == OBJ_INT) {
            auto* integer = static_cast<Ad_Integer_Object*>(obj);
            int updated = integer->value + static_cast<Ad_Integer_Object*>(step_obj)->value;
            if (integer->interned) {
                return ad_make_integer(gc, updated);
            }
            integer->value = updated;
            return obj;
        }
        if (obj->type == OBJ_STRING && step_obj->type == OBJ_STRING) {
            ((Ad_String_Object*) obj)->value += ((Ad_String_Object*) step_obj)->value;
            return obj;
        }
        if (obj->type == OBJ_STRING && step_obj->type == OBJ_INT) {
            ((Ad_String_Object*) obj)->value += std::to_string(((Ad_Integer_Object*) step_obj)->value);
            return obj;
        }
        return nullptr;
    }
    if (op == "-=") {
        if (obj->type == OBJ_INT && step_obj->type == OBJ_INT) {
            auto* integer = static_cast<Ad_Integer_Object*>(obj);
            int updated = integer->value - static_cast<Ad_Integer_Object*>(step_obj)->value;
            if (integer->interned) {
                return ad_make_integer(gc, updated);
            }
            integer->value = updated;
            return obj;
        }
        if (obj->type == OBJ_STRING && step_obj->type == OBJ_STRING) {
            std::string& s = ((Ad_String_Object*) obj)->value;
            const std::string& rem = ((Ad_String_Object*) step_obj)->value;
            size_t pos = s.find(rem);
            if (pos != std::string::npos) {
                s.erase(pos, rem.size());
            }
            return obj;
        }
        return nullptr;
    }
    return nullptr;
}

static void rebindPlusEqualsName(Ad_AST_Node* name, Environment* env, Ad_Object* updated) {
    if (name == nullptr || updated == nullptr) {
        return;
    }
    if (name->type == ST_IDENTIFIER) {
        env->Set(static_cast<Ad_AST_Identifier*>(name)->value, updated);
        return;
    }
    if (name->type != ST_MEMBER_ACCESS || static_cast<Ad_AST_MemberAccess*>(name)->member == nullptr) {
        return;
    }
    auto* access = static_cast<Ad_AST_MemberAccess*>(name);
    if (access->member->type != ST_IDENTIFIER) {
        return;
    }
    const std::string& field = static_cast<Ad_AST_Identifier*>(access->member)->value;
    Environment* slot_env = nullptr;
    if (access->owner != nullptr && access->owner->type == ST_IDENTIFIER) {
        Ad_Object* owner = env->Get(static_cast<Ad_AST_Identifier*>(access->owner)->value);
        if (owner != nullptr && owner->type == OBJ_INSTANCE) {
            slot_env = static_cast<Ad_Class_Instance*>(owner)->instance_environment;
        }
    } else if (access->owner != nullptr && access->owner->type == ST_THIS_EXPRESSION) {
        if (env->isInstanceEnvironment) {
            slot_env = env;
        } else if (env->outer != nullptr && env->outer->isInstanceEnvironment) {
            slot_env = env->outer;
        }
    }
    if (slot_env != nullptr) {
        slot_env->setLocalParam(field, updated);
    }
}

Ad_Object* Evaluator::evalPlusEqualsStatement(Ad_AST_Node* node, Environment *env) {
    Ad_AST_Plus_Equals_Statement* stmt = (Ad_AST_Plus_Equals_Statement*) node;
    std::string op = node->TokenLiteral();
    if (stmt->name->type == ST_INDEX_EXPRESSION) {
        evalPlusEqualsIndexExpression(node, env);
    } else if (stmt->name->type == ST_MEMBER_ACCESS) {
        Ad_Object* obj = EvalMemberAccess(stmt->name, *env);
        if (obj == NULL || IsError(obj)) {
            return obj;
        }
        Ad_Object* step_obj = Eval(stmt->value, *env);
        if (step_obj == NULL || IsError(step_obj)) {
            return step_obj;
        }
        Ad_Object* updated = applyPlusMinusEqualsInPlace(obj, step_obj, op, garbageCollector);
        if (updated != nullptr && updated != obj) {
            rebindPlusEqualsName(stmt->name, env, updated);
        }
    } else {
        Ad_AST_Identifier *ident = (Ad_AST_Identifier*) stmt->name;
        Ad_Object *obj = env->Get(ident->value);
        if (obj == NULL || IsError(obj)) {
            return obj;
        }

        Ad_Object *step_obj = Eval(stmt->value, *env);
        if (step_obj == NULL || IsError(step_obj)) {
            return step_obj;
        }

        Ad_Object* updated = applyPlusMinusEqualsInPlace(obj, step_obj, op, garbageCollector);
        if (updated != nullptr && updated != obj) {
            env->Set(ident->value, updated);
        }
    }
    return NULL;
}

Ad_Object* Evaluator::evalPlusEqualsIndexExpression(Ad_AST_Node* node, Environment *env) {
    Ad_AST_Plus_Equals_Statement* stmt = (Ad_AST_Plus_Equals_Statement*) node;
    Ad_AST_IndexExpression* idxExpr = (Ad_AST_IndexExpression*) stmt->name;
    Ad_Object *obj = Eval(idxExpr->left, *env);
    if (IsError(obj)) {
        return obj;
    }
    Ad_Object* index = Eval(idxExpr->index, *env);
    if (IsError(index)) {
        return index;
    }
    if (obj->type == OBJ_LIST) {
        Ad_List_Object* target = (Ad_List_Object*) obj;
        Ad_Object* valObj = Eval(stmt->value, *env);
        Ad_Integer_Object* idxValue = (Ad_Integer_Object*) index;
        Ad_Object* slot = target->elements[idxValue->value];
        Ad_Object* updated = applyPlusMinusEqualsInPlace(slot, valObj, node->TokenLiteral(), garbageCollector);
        if (updated != nullptr && updated != slot) {
            target->elements[idxValue->value] = updated;
        }
    }
    if (obj->type == OBJ_HASH) {
        std::hash<std::string> hash_string;
        Ad_Hash_Object* target = (Ad_Hash_Object*) obj;
        Ad_Object* valObj = Eval(stmt->value, *env);
        std::string hash = std::to_string(hash_string(index->Hash()));
        Ad_Object* oldObj = target->pairs[hash].value;
        Ad_Object* updated = applyPlusMinusEqualsInPlace(oldObj, valObj, node->TokenLiteral(), garbageCollector);
        if (updated != nullptr && updated != oldObj) {
            target->pairs[hash].value = updated;
        }
    }
    return NULL;
}

Ad_Object* Evaluator::evalSubListIndexExpression(Ad_Object *left, Ad_Object *index, Ad_Object *indexEnd, Ad_Object *step) {
    int i1 = ((Ad_Integer_Object*) index)->value;
    int i2 = ((Ad_Integer_Object*) indexEnd)->value;
    int i3 = ((Ad_Integer_Object*) step)->value;
    return newSubList(left, i1, i2, i3);
}

Ad_Object* Evaluator::evalSubListIndexExpressionWithIndexStartMissing(Ad_Object *left, Ad_Object *index, Ad_Object *indexEnd, Ad_Object *step) {
    int i3 = ((Ad_Integer_Object*) step)->value;
    if (i3 > 0) {
        int i1 = 0;
        int i2 = ((Ad_Integer_Object*) indexEnd)->value;
        return newSubList(left, i1, i2, i3);
    } else {
        int i1 = INT_MAX;
        int i2 = ((Ad_Integer_Object*) indexEnd)->value;
        return newSubList(left, i1, i2, i3);
    }
}

Ad_Object* Evaluator::evalSubListIndexExpressionWithIndexEndMissing(Ad_Object *left, Ad_Object *index, Ad_Object *indexEnd, Ad_Object *step) {
    int i3 = ((Ad_Integer_Object*) step)->value;
    if (i3 > 0) {
        int i1 = ((Ad_Integer_Object*) index)->value;
        int i2 = ((Ad_List_Object*) left)->elements.size();
        return newSubList(left, i1, i2, i3);
    } else {
        int i1 = ((Ad_Integer_Object*) index)->value;
        int i2 = -INT_MAX;
        return newSubList(left, i1, i2, i3);
    }
}

Ad_Object* Evaluator::evalSubListIndexExpressionWithIndexStartAndIndexEndMissing(Ad_Object *left, Ad_Object *index, Ad_Object *indexEnd, Ad_Object *step) {
    int i3 = ((Ad_Integer_Object*) step)->value;
    if (i3 > 0) {
        int i1 = 0;
        int i2 = ((Ad_List_Object*) left)->elements.size();
        return newSubList(left, i1, i2, i3);
    } else {
        int i1 = ((Ad_List_Object*) left)->elements.size() - 1;
        int i2 = -INT_MAX;
        return newSubList(left, i1, i2, i3);
    }
}

Ad_Object* Evaluator::evalSubListIndexExpressionWithAllMissing(Ad_Object *left, Ad_Object *index, Ad_Object *indexEnd, Ad_Object *step) {
    int max = ((Ad_List_Object*) left)->elements.size();
    return newSubList(left, 0, max, 1);
}

Ad_Object* Evaluator::newSubList(Ad_Object* target, int i1, int i2, int step) {
    std::vector<Ad_Object*> elements;
    int max = ((Ad_List_Object*) target)->elements.size();

    if (step < 0 && i1 < -max) {
        return new Ad_List_Object();
    }

    if (step < 0 && i1 >= max) {
        i1 = INT_MAX;
    }

    if (step < 0 && i2 < -max) {
        i2 = -INT_MAX;
    }

    if (i1 == INT_MAX) {
		i1 = max - 1;
	} else {
		if (i1 < -max) i1 = -max;
		if (i1 < 0) i1 += max;
		if (i1 > max) i1 = max;
	}

	if (i2 == -INT_MAX) {
		i2 = -1;
	} else {
		if (i2 < -max) i2 = -max;
		if (i2 < 0) i2 += max;
		if (i2 > max) i2 = max;
	}

    if (step > 0) {
		for (int i = i1; i < i2; i += step) {
			elements.push_back(((Ad_List_Object*)target)->elements.at(i)->copy(garbageCollector));
		}
	} else if (step < 0) {
		for (int i = i1; i > i2; i += step) {
			elements.push_back(((Ad_List_Object*)target)->elements.at(i)->copy(garbageCollector));
		}
	}

    return new Ad_List_Object(elements);
}

Ad_Object* Evaluator::evalSubStringIndexExpression(Ad_Object* left, Ad_Object* index, Ad_Object* indexEnd, Ad_Object* step) {
	int max = ((Ad_String_Object*) left)->value.size();
	int idx = ((Ad_Integer_Object*) index)->value;
	int idx_end = ((Ad_Integer_Object*) indexEnd)->value;
	int idx_step = 1;

	if (step != NULL) {
		idx_step = ((Ad_Integer_Object*) step)->value;
	}

	if (idx < -max) idx = -max;
	if (idx < 0) idx += max;
	if (idx >= max) idx = max;

	if (idx_end < -max) idx_end = -max;
	if (idx_end < 0) idx_end += max;
	if (idx_end >= max) idx_end = max;

	// aici tratez cazurile extreme

	if (idx < idx_end && idx_step < 0) {
		return new Ad_String_Object("");
	}
	if (idx > idx_end && idx_step > 0) {
		return new Ad_String_Object("");
	}

	// END aici tratez cazurile extreme

	int i1 = ((Ad_Integer_Object*) index)->value;
	int i2 = ((Ad_Integer_Object*) indexEnd)->value;
	int i3 = ((Ad_Integer_Object*) step)->value;
	return newSubString(left, i1, i2, i3);
}

Ad_Object* Evaluator::evalSubStringIndexExpressionWithIndexStartMissing(Ad_Object* left, Ad_Object* index, Ad_Object* indexEnd, Ad_Object* step) {
	Ad_String_Object* target = (Ad_String_Object*) left;
	int start = 0;
	int end = ((Ad_Integer_Object*) indexEnd)->value;
	if (end < 0) {
		end += target->value.size();
	}
	int inc = 1;
	if (step != NULL) {
		inc = ((Ad_Integer_Object*) step)->value;
	}
	return newSubString(target, start, end, inc);
}

Ad_Object* Evaluator::evalSubStringIndexExpressionWithIndexEndMissing(Ad_Object* left, Ad_Object* index, Ad_Object* indexEnd, Ad_Object* step) {
	Ad_String_Object* target = (Ad_String_Object*) left;
	int start = ((Ad_Integer_Object*) index)->value;
	int end = target->value.size();
	int inc = ((Ad_Integer_Object*) step)->value;
	return newSubString(target, start, end, inc);
}

Ad_Object* Evaluator::evalSubStringIndexExpressionWithIndexAndIndexEndMissing(Ad_Object* left, Ad_Object* index, Ad_Object* indexEnd, Ad_Object* step) {
	Ad_String_Object* target = (Ad_String_Object*) left;
	int start = 0;
	int end;
	int inc = ((Ad_Integer_Object*) step)->value;
	if (start >= 0 && inc >= 0) {
		end = target->value.size();
	} else {
		end = target->value.size() - 1;
	}
	return newSubString(target, start, end, inc);
}

Ad_Object* Evaluator::evalSubStringIndexExpressionWithAllMissing(Ad_Object* left, Ad_Object* index, Ad_Object* indexEnd, Ad_Object* step) {
	Ad_String_Object* target = (Ad_String_Object*) left;
	return new Ad_String_Object(target->value);
}

Ad_Object* Evaluator::newSubString(Ad_Object *target, int i1, int i2, int step) {
    std::string original = ((Ad_String_Object*) target)->value;
    std::string result = "";

    /* edge cases */
	if (i1 < 0 && i2 < 0 && step > 0) {
		i1 += original.length();
		i2 += original.length();
	} else if (i1 < 0 && i2 < 0 && step < 0) {
		i1 += original.length();
		if (i2 < -original.length()) {
			i2 = -1;
		} else {
			i2 += original.length();
		}
	} else if (i1 < 0 && i2 == original.length() && step < 0) {
		if (i1 < -original.length()) {
			return new Ad_String_Object("");
		}
		i1 += original.length();
		i2 = -1;
	} else if (i1 < 0 && i2 > 0) {
		i1 += original.length();
	} else if (i1 > 0 && i2 < 0 && step < 0) {
		i2 += original.length();
	} else if (i1 >= 0 && i2 < 0 && step > 0) {
		i2 += original.length();
	} else if (i1 < 0 && i2 >= 0 && step < 0) {
		i1 += original.length();
	} else if (i1 == 0 && i2 > 0 && step < 0) {
		i1 += original.length() - 1;
		if (i2 == original.length() - 1) {
			i2 = -1;
		}
	}
	/* end edge cases */

	if (i1 < i2 && step > 0) {
		for (int i = i1; i < i2; i += step) {
			result += original.at(i);
		}
	} else if (i1 > i2 && step < 0) {
		for (int i = i1; i > i2; i += step) {
			result += original.at(i);
		}
	} else if (i1 < i2 && step < 0) {
		for (int i = i2; i >= i1; i += step) {
			result += original.at(i);
		}
	}

	return new Ad_String_Object(result);
}

bool Evaluator::IsTruthy(Ad_Object* obj) {
    if (obj == NULL) return false;
    if (obj == &NULLOBJECT) return false;
    if (obj == &TRUE) return true;
    if (obj == &FALSE) return false;
    return true;
}

bool Evaluator::IsError(Ad_Object* obj) {
    if (obj == NULL) return false;
    return obj->type == OBJ_ERROR;
}

Ad_Object* Evaluator::NativeBoolToBooleanObject(bool value) {
    if (value) return &TRUE;
    return &FALSE;
}

Ad_Object* Evaluator::EvalString(Ad_AST_Node* node, Environment &env) {
    Ad_String_Object* obj = new Ad_String_Object(((Ad_AST_String*)node)->value);
    garbageCollector->addObject(obj);
    return obj;
}

Ad_Object* Evaluator::NewError(std::string message) {
    Ad_Error_Object* obj = new Ad_Error_Object(message);
    garbageCollector->addObject(obj);
    return obj;
}

bool Evaluator::validateNumberOfArguments(std::vector<int> accepterNumberArguments, int argumentSize) {
    for (std::vector<int>::iterator it = accepterNumberArguments.begin() ; it != accepterNumberArguments.end(); ++it) {
        if (*it == argumentSize) return true;
    }
    return false;
}


void Evaluator::setGarbageCollector(GarbageCollector *gc) {
    garbageCollector = gc;
}

void Evaluator::initRuntimeStatistics() {
    eval_times_per_statement_type[ST_PROGRAM] = 0;
    eval_times_per_statement_type[ST_LET_STATEMENT] = 0;
    eval_times_per_statement_type[ST_RETURN_STATEMENT] = 0;
    eval_times_per_statement_type[ST_EXPRESSION_STATEMENT] = 0;
    eval_times_per_statement_type[ST_IDENTIFIER] = 0;
    eval_times_per_statement_type[ST_INTEGER] = 0;
    eval_times_per_statement_type[ST_FLOAT] = 0;
    eval_times_per_statement_type[ST_BOOLEAN] = 0;
    eval_times_per_statement_type[ST_INFIX_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_PREFIX_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_CALL_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_IF_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_BLOCK_STATEMENT] = 0;
    eval_times_per_statement_type[ST_FUNCTION_LITERAL] = 0;
    eval_times_per_statement_type[ST_WHILE_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_STRING_LITERAL] = 0;
    eval_times_per_statement_type[ST_LIST_LITERAL] = 0;
    eval_times_per_statement_type[ST_INDEX_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_HASH_LITERAL] = 0;
    eval_times_per_statement_type[ST_ASSIGN_STATEMENT] = 0;
    eval_times_per_statement_type[ST_DEF_STATEMENT] = 0;
    eval_times_per_statement_type[ST_CLASS_STATEMENT] = 0;
    eval_times_per_statement_type[ST_MEMBER_ACCESS] = 0;
    eval_times_per_statement_type[ST_COMMENT] = 0;
    eval_times_per_statement_type[ST_PREFIX_INCREMENT] = 0;
    eval_times_per_statement_type[ST_POSTFIX_INCREMENT] = 0;
    eval_times_per_statement_type[ST_FOR_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_BREAK_STATEMENT] = 0;
    eval_times_per_statement_type[ST_CONTINUE_STATEMENT] = 0;
    eval_times_per_statement_type[ST_NULL_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_THIS_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_SUPER_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_SPAWN_EXPRESSION] = 0;
    eval_times_per_statement_type[ST_AWAIT_EXPRESSION] = 0;
}

void Evaluator::printRuntimeStatistics() {
    std::cout << "runtime per statement types:\n";
    for (const std::pair<const StatementType, double> info : eval_times_per_statement_type) {
        std::cout << statement_type_map[info.first] << " ran for " << info.second << "secs\n";
    }
}

AdRunSliceResult Evaluator::runWorkSlice(AdTaskExecutionContext& ctx, const std::function<Ad_Object*()>& work) {
    if (ctx.checkpoint_budget == 0) {
        ctx.checkpoint_budget = 1;
    }
    if (ctx.remaining_budget == 0) {
        ctx.remaining_budget = ctx.checkpoint_budget;
    }
    AdTaskExecutionContext* prev = ad_tls_task_ctx();
    Evaluator* prev_eval = g_tls_evaluator;
    ad_tls_set_task_ctx(&ctx);
    g_tls_evaluator = this;
    AdRunSliceResult result;
    try {
        Ad_Object* computed = work();
        if (computed != nullptr && computed->type == OBJ_RETURN_VALUE) {
            computed = ((Ad_ReturnValue_Object*)computed)->value;
        }
        if (ctx.yield_requested) {
            result.status = AdRunSliceResult::Status::Yielded;
            result.continuation = [computed](const std::shared_ptr<AdTaskHandle>&, size_t) mutable {
                AdRunSliceResult resumed;
                resumed.status = AdRunSliceResult::Status::Completed;
                resumed.value = computed;
                return resumed;
            };
        } else {
            result.status = AdRunSliceResult::Status::Completed;
            result.value = computed;
        }
        result.checkpoints = ctx.checkpoints;
    } catch (AdSuspendRequest& sr) {
        result.status = AdRunSliceResult::Status::Suspended;
        result.suspend_kind = sr.kind;
        result.wake_at = sr.wake_at;
        result.join_target = sr.join_target;
        result.resume_continuation = std::move(sr.resume_cont);
        if (!result.resume_continuation) {
            result.resume_continuation = [](Ad_Object* v) { return v; };
        }
        result.checkpoints = ctx.checkpoints;
        g_tls_evaluator = prev_eval;
        ad_tls_clear_task_ctx(prev);
        return result;
    } catch (...) {
        g_tls_evaluator = prev_eval;
        ad_tls_clear_task_ctx(prev);
        throw;
    }
    g_tls_evaluator = prev_eval;
    ad_tls_clear_task_ctx(prev);
    return result;
}

AdRunSliceResult ad_eval_resume_slice(const std::shared_ptr<AdTaskHandle>& handle, size_t budget,
                                      const std::function<Ad_Object*(Ad_Object*)>& resume_cont,
                                      Ad_Object* pending, std::exception_ptr pending_error) {
    auto state = std::static_pointer_cast<AdTaskEvalState>(handle->frontend_state);
    Evaluator inner;
    if (state) {
        inner.setGarbageCollector(state->gc.get());
        inner.task_scheduler_ = state->sched;
        inner.eval_program_root_ = state->prog;
    }
    AdTaskExecutionContext ctx;
    ctx.task = handle;
    ctx.checkpoint_budget = budget;
    ctx.remaining_budget = budget;
    return inner.runWorkSlice(ctx, [&]() {
        if (pending_error) {
            std::rethrow_exception(pending_error);
        }
        if (resume_cont) {
            return resume_cont(pending);
        }
        return pending;
    });
}

AdRunSliceResult Evaluator::runCallableSlice(AdTaskExecutionContext& ctx, Ad_Object* callee, std::vector<Ad_Object*> args,
                                            Environment* call_env) {
    return runWorkSlice(ctx, [&]() {
        g_ad_apply_function_disable_async = true;
        Ad_Object* r = ApplyFunction(callee, args, {}, *call_env);
        g_ad_apply_function_disable_async = false;
        return r;
    });
}

namespace {

struct AdSpawnPthreadPayload {
    Ad_AST_Program* prog{nullptr};
    std::shared_ptr<std::promise<Ad_Object*>> prom;
    Ad_Object* callee{nullptr};
    std::vector<Ad_Object*> args;
    Environment* call_env{nullptr};
};

void* ad_spawn_pthread_main(void* p) {
    auto* pl = static_cast<AdSpawnPthreadPayload*>(p);
    try {
        GarbageCollector local_gc;
        Evaluator eval;
        eval.setGarbageCollector(&local_gc);
        eval.eval_program_root_ = pl->prog;
        g_ad_apply_function_disable_async = true;
        Ad_Object* v = eval.ApplyFunction(pl->callee, pl->args, {}, *pl->call_env);
        g_ad_apply_function_disable_async = false;
        pl->prom->set_value(v);
    } catch (...) {
        try {
            pl->prom->set_exception(std::current_exception());
        } catch (...) {
        }
    }
    delete pl;
    return nullptr;
}

}  // namespace

Ad_Object* Evaluator::spawnCall(Ad_Object* callee, std::vector<Ad_Object*> args, Environment* call_env) {
    if (callee == nullptr || callee->type != OBJ_FUNCTION) {
        Ad_Error_Object* err = new Ad_Error_Object("spawn() requires a user function");
        garbageCollector->addObject(err);
        return err;
    }
    auto sched = task_scheduler_;
    if (sched) {
        auto state = make_task_eval_state(this);
        std::shared_ptr<AdTaskHandle> h = sched->submitPreemptible(
            [state, callee, args, call_env](const std::shared_ptr<AdTaskHandle>& handle, size_t budget) {
                handle->frontend_kind = AdTaskFrontendKind::Eval;
                handle->frontend_state = state;
                AdTaskExecutionContext ctx;
                ctx.task = handle;
                ctx.checkpoint_budget = budget;
                ctx.remaining_budget = budget;
                Evaluator inner;
                inner.setGarbageCollector(state->gc.get());
                inner.task_scheduler_ = state->sched;
                inner.eval_program_root_ = state->prog;
                return inner.runCallableSlice(ctx, callee, args, call_env);
            });
        Ad_Task_Object* t = new Ad_Task_Object();
        t->handle = std::move(h);
        t->handle->kept_alive.push_back(callee);
        for (Ad_Object* arg : args) {
            t->handle->kept_alive.push_back(arg);
        }
        garbageCollector->addObject(t);
        return t;
    }

    auto handle = std::make_shared<AdTaskHandle>();
    auto prom = std::make_shared<std::promise<Ad_Object*>>();
    handle->future = prom->get_future();
    auto pl = new AdSpawnPthreadPayload{eval_program_root_, std::move(prom), callee, std::move(args), call_env};
    pthread_t tid{};
    constexpr size_t kStack = 8u * 1024u * 1024u;
    if (!start_pthread_with_stack(kStack, ad_spawn_pthread_main, pl, &tid)) {
        delete pl;
        Ad_Error_Object* err = new Ad_Error_Object("failed to spawn thread");
        garbageCollector->addObject(err);
        return err;
    }
    handle->overflow_pthread = tid;
    handle->has_overflow_pthread = true;
    Ad_Task_Object* t = new Ad_Task_Object();
    t->handle = std::move(handle);
    garbageCollector->addObject(t);
    return t;
}