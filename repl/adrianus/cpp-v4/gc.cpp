#include "gc.h"
#include "environment.h"
#include "objects.h"
#include "vm/objects.h"
#include "vm/vm.h"
#include "vm/vm_context.h"
#include <cstdint>

extern Ad_Null_Object NULLOBJECT;

namespace {

bool looks_like_heap_object(Ad_Object* obj) {
    if (obj == nullptr || obj == &NULLOBJECT) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(obj);
    if (addr < 0x1000) {
        return false;
    }
    if (addr % alignof(Ad_Object) != 0) {
        return false;
    }
    return true;
}

bool is_known_object_type(Ad_Object_Type type) {
    return type <= OBJ_RUNTIME_BOUND_METHOD;
}

} // namespace

GarbageCollector::GarbageCollector() {
    head = NULL;
    tail = NULL;
    mainEnv = NULL;

    cycle1 = 0;
    cycle2 = 0;
    cycle3 = 0;
    cycleVM = 0;
}

GarbageCollector::~GarbageCollector() {
    //std::cout << "when quitting garbage collector i still have " << gc_environments.size() << " environments\n";
    forceFreeEnvironments();
    drainIntegerFreelist();
}

void GarbageCollector::addEnvironment(Environment *env) {
    //std::cout << "added new environment to gc\n";
    gc_environments.push_back(env);
}

void GarbageCollector::sweepEnvironments() {
    cycle1++;
    if (cycle1 < maxCycle1) {
        return;
    }
    cycle1 = 0;
    size_t write = 0;
    for (size_t read = 0; read < gc_environments.size(); ++read) {
        Environment* env = gc_environments[read];
        if (env->ref_count > 0) {
            gc_environments[write++] = env;
        } else {
            free_Ad_environment_memory(env);
        }
    }
    gc_environments.resize(write);
}

void GarbageCollector::forceFreeEnvironments() {
    for (Environment *env : gc_environments) {
        env->ref_count = 0;
        free_Ad_environment_memory(env);
    }
}

void GarbageCollector::clearAstNodes() {
    gc_ast_nodes.clear();
}

void GarbageCollector::clearEnvironments() {
    gc_environments.clear();
}

void GarbageCollector::clearObjects() {
    gc_objects.clear();
}

void GarbageCollector::scheduleEnvironmentToDECREF(Environment *env) {
    scheduled_to_DECREF_environments.push_back(env);
}

void GarbageCollector::consumeScheduledDECREFEnvironments() {
    cycle3++;
    if (cycle3 < maxCycle3) {
        return;
    }
    cycle3 = 0;
    for (Environment *env : scheduled_to_DECREF_environments) {
        Ad_DECREF(env);
    }
    scheduled_to_DECREF_environments.clear();
}

void GarbageCollector::addObject(Ad_Object* obj) {
    if (obj == NULL) return;
    if (obj->type == OBJ_INT && static_cast<Ad_Integer_Object*>(obj)->interned) {
        return;
    }
    obj->marked = !live_mark;
    ++objects_since_collect;
    if (head == NULL) {
        head = tail = obj;
        obj->prev = NULL;
        obj->next = NULL;
    } else {
        tail->next = obj;
        obj->prev = tail;
        obj->next = NULL;
        tail = obj;
    }
}

bool GarbageCollector::collectionDue() const {
    return objects_since_collect >= collect_threshold;
}

void GarbageCollector::noteCollected() {
    size_t live = 0;
    for (Ad_Object* iter = head; iter != nullptr; iter = iter->next) {
        ++live;
    }
    objects_since_collect = 0;
    size_t doubled = live * 2;
    if (doubled < 256) {
        doubled = 256;
    }
    collect_threshold = doubled;
}

void GarbageCollector::markObjects() {
    if (mainEnv != NULL) {
        for (const std::pair<const std::string, Ad_Object*>& it : mainEnv->store) {
            markObject(it.second);
        }
    } else {
        //std::cout << "oops!!! nu am environment principal\n";
    }
    
    // for each entry in all environment visit all the objects and mark them
    for (Environment *env : gc_environments) {
        //if (env->bootstrap != NULL) {
        //    // TODO: handle the bootstrap event
        //}
        for (const std::pair<const std::string, Ad_Object*>& it : env->store) {
            markObject(it.second);
        }

        for(std::unordered_map<std::string, Environment* >::const_iterator it = env->siblings.begin(); it != env->siblings.end(); ++it) {
            for (const std::pair<const std::string, Ad_Object*>& j : it->second->store) {
                markObject(j.second);
            }
        }
    }
}

void GarbageCollector::markObject(Ad_Object* root) {
    std::vector<Ad_Object*> work;
    work.push_back(root);
    while (!work.empty()) {
        Ad_Object* obj = work.back();
        work.pop_back();
        if (!looks_like_heap_object(obj)) {
            continue;
        }
        if (obj->marked == live_mark) {
            continue;
        }
        if (!is_known_object_type(obj->type)) {
            continue;
        }
        obj->marked = live_mark;
        switch (obj->type) {
        case OBJ_NULL:
        case OBJ_INT:
        case OBJ_FLOAT:
        case OBJ_BOOL:
        case OBJ_STRING:
        case OBJ_FUNCTION:
        case OBJ_ERROR:
        case OBJ_BUILTIN:
        case OBJ_SIGNAL:
        case OBJ_CLASS:
        case OBJ_FILE:
        case OBJ_SOCKET:
        case OBJ_BREAK:
        case OBJ_CONTINUE:
            break;
        case OBJ_RETURN_VALUE: {
            if (Ad_Object* value = ((Ad_ReturnValue_Object*)obj)->value) {
                work.push_back(value);
            }
            break;
        }
        case OBJ_LIST: {
            Ad_List_Object *listObject = (Ad_List_Object*) obj;
            for (Ad_Object* element : listObject->elements) {
                work.push_back(element);
            }
            break;
        }
        case OBJ_HASH: {
            Ad_Hash_Object *hashObject = (Ad_Hash_Object*) obj;
            for(std::unordered_map<std::string, HashPair>::iterator it = hashObject->pairs.begin(); it != hashObject->pairs.end(); it++) {
                work.push_back(it->second.GetKey());
                work.push_back(it->second.GetValue());
            }
            break;
        }
        case OBJ_INSTANCE: {
            Ad_Class_Instance* instanceObject = (Ad_Class_Instance*) obj;
            work.push_back(instanceObject->klass_object);
            if (instanceObject->instance_environment != nullptr) {
                for (const std::pair<const std::string, Ad_Object*>& it :
                     instanceObject->instance_environment->store) {
                    work.push_back(it.second);
                }
            }
            break;
        }
        case OBJ_THREAD: {
            Ad_Thread_Object* threadObject = (Ad_Thread_Object*) obj;
            work.push_back(threadObject->callback);
            work.push_back(threadObject->result);
            for (Ad_Object* param : threadObject->params) {
                work.push_back(param);
            }
            break;
        }
        case OBJ_TASK: {
            Ad_Task_Object* task_object = (Ad_Task_Object*)obj;
            if (task_object->handle) {
                for (Ad_Object* kept : task_object->handle->kept_alive) {
                    work.push_back(kept);
                }
            }
            break;
        }
        case OBJ_COMPILED_FUNCTION: {
            auto* fn = static_cast<AdCompiledFunction*>(obj);
            for (Ad_Object* default_value : fn->default_arg_values) {
                if (default_value != nullptr) {
                    work.push_back(default_value);
                }
            }
            break;
        }
        case OBJ_CLOSURE: {
            AdClosureObject* closure = static_cast<AdClosureObject*>(obj);
            work.push_back(closure->fn);
            for (Ad_Object* free_var : closure->free_vars) {
                if (free_var != nullptr) {
                    work.push_back(free_var);
                }
            }
            if (closure->bound_owner != nullptr) {
                work.push_back(closure->bound_owner);
            }
            break;
        }
        case OBJ_COMPILED_CLASS: {
            AdCompiledClass* klass = static_cast<AdCompiledClass*>(obj);
            for (const auto& entry : klass->methods) {
                work.push_back(entry.second);
            }
            for (AdCompiledFunction* initializer : klass->field_initializers) {
                work.push_back(initializer);
            }
            for (AdCompiledClass* super_class : klass->supers) {
                work.push_back(super_class);
            }
            break;
        }
        case OBJ_COMPILED_INSTANCE: {
            AdCompiledInstance* instance = static_cast<AdCompiledInstance*>(obj);
            work.push_back(instance->klass);
            for (Ad_Object* field : instance->fields) {
                if (field != nullptr) {
                    work.push_back(field);
                }
            }
            break;
        }
        case OBJ_BOUND_METHOD: {
            AdBoundMethod* bound = static_cast<AdBoundMethod*>(obj);
            work.push_back(bound->owner);
            work.push_back(bound->bound_method);
            break;
        }
        case OBJ_RUNTIME_BOUND_METHOD: {
            AdRuntimeBoundMethod* bound = static_cast<AdRuntimeBoundMethod*>(obj);
            work.push_back(bound->receiver);
            break;
        }

        default: {
            std::cerr << "MEMORY ERROR!!! garbage collection inconsistency! type="
                      << static_cast<int>(obj->type) << "\n";
            break;
        }
        }
    }
}

void GarbageCollector::unmarkAllObjects() {
    Ad_Object* iter = head;
    int count = 0;
    while (iter != NULL) {
        iter->marked = false;
        iter = iter->next;
        count++;
    }
    //std::cout << "unmarking " << count << " objects\n";
}

void GarbageCollector::sweepObjects() {
    //return;
    std::vector<Ad_Object*>* freelist_prev = ad_exchange_integer_freelist(&integer_freelist);
    const bool recycle_prev = ad_exchange_integer_recycle(true);
    Ad_Object* iter = head;
    while(iter != NULL) {
        Ad_Object *target = NULL;
        if (iter->marked != live_mark) {
            if (iter == head && iter == tail) {
                head = NULL;
                tail = NULL;
            } else if (iter == head) {
                head = iter->next;
                head->prev = NULL;
            } else if (iter == tail) {
                tail = tail->prev;
                tail->next = NULL;
            } else {
                Ad_Object *p = iter->prev;
                Ad_Object *n = iter->next;
                p->next = n;
                n->prev = p;
            }
            target = iter;
        }
        iter = iter->next;
        if (target) {
            // free the object
            free_Ad_Object_memory(target);
            //std::cout << target->Inspect() << "\n"; // asta merge daca nu fac free inainte cu metoda veche
        }
    }
    ad_exchange_integer_recycle(recycle_prev);
    ad_exchange_integer_freelist(freelist_prev);
    live_mark = !live_mark;
}

int GarbageCollector::getTotalResidualGCObjects() {
    int result = 0;
    Ad_Object* iter = head;
    while(iter != NULL) {
        iter = iter->next;
        result++;
    }
    return result;
}

void GarbageCollector::forceFreeObjects() {
    // Detach first. Destroying a task drops its heap, and that collector must not
    // change which objects this walk still has to free.
    const bool recycle_prev = ad_exchange_integer_recycle(false);
    Ad_Object* iter = head;
    head = nullptr;
    tail = nullptr;
    while (iter != nullptr) {
        Ad_Object* next = iter->next;
        iter->prev = nullptr;
        iter->next = nullptr;
        free_Ad_Object_memory(iter);
        iter = next;
    }
    drainIntegerFreelist();
    ad_exchange_integer_recycle(recycle_prev);
}

void GarbageCollector::drainIntegerFreelist() {
    const bool recycle_prev = ad_exchange_integer_recycle(false);
    for (Ad_Object* obj : integer_freelist) {
        if (obj == nullptr) {
            continue;
        }
        obj->prev = nullptr;
        obj->next = nullptr;
        free_Ad_Object_memory(obj);
    }
    integer_freelist.clear();
    ad_exchange_integer_recycle(recycle_prev);
}

void GarbageCollector::markObjects(Ad_Object** stack, int sp) {
    if (stack == nullptr || sp <= 0) {
        return;
    }
    for (int i = 0; i < sp; ++i) {
        markObject(stack[i]);
    }
}

void GarbageCollector::markObjectsVM(VM* vm) {
    auto mark_vm_roots = [this](VM* v) {
        if (v == nullptr) {
            return;
        }
        for (int i = 0; i < v->sp && i < v->stackSize; ++i) {
            markObject(v->stack[i]);
        }
        for (int i = 0; i < v->frames_index && i < static_cast<int>(v->frames.size()); ++i) {
            markObject(v->frames[static_cast<size_t>(i)].cl);
            markObject(v->frames[static_cast<size_t>(i)].bound_instance);
        }
        for (Ad_Object* global : v->globals) {
            markObject(global);
        }
        for (Ad_Object* constant : v->constants) {
            markObject(constant);
        }
        for (Ad_Object* constant : v->last_loaded_bytecode.constants) {
            markObject(constant);
        }
    };

    mark_vm_roots(vm);
    VM* current = ad_current_vm();
    if (current != nullptr && current != vm) {
        mark_vm_roots(current);
    }

    if (mainEnv != NULL) {
        for (const std::pair<const std::string, Ad_Object*>& it : mainEnv->store) {
            markObject(it.second);
        }
    }
    for (Environment* env : gc_environments) {
        for (const std::pair<const std::string, Ad_Object*>& it : env->store) {
            markObject(it.second);
        }
        for (std::unordered_map<std::string, Environment*>::const_iterator it = env->siblings.begin();
             it != env->siblings.end(); ++it) {
            for (const std::pair<const std::string, Ad_Object*>& j : it->second->store) {
                markObject(j.second);
            }
        }
    }
}

void GarbageCollector::sweepObjectsVM() {
    sweepObjects();
}
