# frozen_string_literal: true
# typed: false

module T::Props

  # Helper for generating methods that replace themselves with a specialized
  # version on first use. The main use case is when we want to generate a
  # method using the full set of props on a class; we can't do that during
  # prop definition because we have no way of knowing whether we are defining
  # the last prop.
  #
  # See go/M8yrvzX2 (Stripe-internal) for discussion of security considerations.
  # In outline, while `class_eval` is a bit scary, we believe that as long as
  # all inputs are defined in version control (and this is enforced by calling
  # `disable_lazy_evaluation!` appropriately), risk isn't significantly higher
  # than with build-time codegen.
  module HasLazilySpecializedMethods
    extend T::Sig

    class SourceEvaluationDisabled < RuntimeError
      def initialize
        super("Evaluation of lazily-defined methods is disabled")
      end
    end

    # Disable any future evaluation of lazily-defined methods.
    #
    # This is intended to be called after startup but before interacting with
    # the outside world, to limit attack surface for our `class_eval` use.
    #
    # Note it does _not_ prevent explicit calls to `eagerly_define_lazy_methods!`
    # from working.
    sig { void }
    def self.disable_lazy_evaluation!
      @lazy_evaluation_disabled ||= true
    end

    sig { returns(T::Boolean) }
    def self.lazy_evaluation_enabled?
      !@lazy_evaluation_disabled
    end

    # The generated source for a lazily-defined method is a pure function of the
    # prop shape (names, serialized forms, default literals, and fully-qualified
    # type names), so byte-identical source is produced for every class of the
    # same shape -- e.g. thousands of same-shaped T::Structs. Ruby parse+compile
    # dominates prop-definition cost, so we compile each distinct source string
    # exactly once into an anonymous module and hand the compiled method back to
    # each class. Callers copy it onto the class with `define_method` (not
    # `include`), which keeps the class's ancestry, method owner, super
    # resolution, and placeholder-overwrite semantics identical to `class_eval`;
    # only the constant-resolution cref differs (from the class to this module),
    # which is immaterial because generated names are fully qualified from the
    # top level.
    @module_cache = T.let({}, T::Hash[String, Module])
    @module_cache_mutex = T.let(Mutex.new, Mutex)

    # Prepended to every compiled source so that generated string literals (e.g.
    # the `hash["key"]` reads in the deserializer) are frozen and shared instead
    # of allocating a per-call chilled String under Prism. Generators must not
    # emit code that depends on a literal being unfrozen or freshly allocated;
    # where per-call freshness is required (defaulted String props) they emit an
    # explicit `.dup`.
    FROZEN_STRING_LITERAL_PREFIX = "# frozen_string_literal: true\n"

    sig { params(source: String).returns(Module).checked(:never) }
    def self.compiled_module_for(source)
      # Applied before the cache lookup so the eager and lazy paths compile
      # byte-identical source and share cache keys.
      source = "#{FROZEN_STRING_LITERAL_PREFIX}#{source}"
      @module_cache_mutex.synchronize do
        @module_cache[source] ||= Module.new.tap do |m|
          T::Configuration.without_ruby_warnings do
            m.module_eval(source)
          end
        end
      end
    end

    module DecoratorMethods
      extend T::Sig

      # Maps a lazily-defined method name to its generator. A generator is
      # normally a Symbol naming a private generator method (e.g.
      # :generate_serialize_source), invoked with `send` -- the zero-allocation
      # internal convention. For backward compatibility with external
      # DecoratorMethods extensions written against the pre-Symbol calling
      # convention, a generator may instead be a block (Proc), invoked with
      # `call`. Both resolve against this decorator instance, so overrides are
      # honored identically; every evaluation site therefore dispatches with
      # `generator.is_a?(Symbol) ? send(generator) : generator.call`.
      sig { returns(T::Hash[Symbol, T.untyped]).checked(:never) }
      private def lazily_defined_methods
        @lazily_defined_methods ||= {}
      end

      # Optional non-generated bodies (plain Ruby procs, not source strings) to
      # install for a lazily-defined method when evaluation has been disabled,
      # instead of raising. Registered by callers -- notably object
      # construction -- that must keep working after disable_lazy_evaluation!.
      sig { returns(T::Hash[Symbol, T.untyped]).checked(:never) }
      private def lazily_defined_method_fallbacks
        @lazily_defined_method_fallbacks ||= {}
      end

      # Extra method names that a lazily-defined method's generated source also
      # defines, and which should be installed from that same compiled module when
      # the entry point is evaluated -- without each getting its own first-use
      # placeholder or generator pass. Used for helper methods that are only ever
      # reached from the (already-specialized) entry point, so they never need to
      # trigger their own lazy evaluation. Maps entry name => [companion names].
      sig { returns(T::Hash[Symbol, T::Array[Symbol]]).checked(:never) }
      private def lazily_defined_method_companions
        @lazily_defined_method_companions ||= {}
      end

      # See lazily_defined_methods for the Symbol-or-block generator convention.
      sig { returns(T::Hash[Symbol, T.untyped]).checked(:never) }
      private def lazily_defined_vm_methods
        @lazily_defined_vm_methods ||= {}
      end

      sig { params(name: Symbol).void }
      private def eval_lazily_defined_method!(name)
        if !HasLazilySpecializedMethods.lazy_evaluation_enabled?
          fallback = lazily_defined_method_fallbacks[name]
          # No source is evaluated here: the fallback is a hand-written proc, so
          # installing it does not violate the class_eval lockdown that
          # disable_lazy_evaluation! establishes. It only replaces the
          # first-use placeholder so callers that require the method to keep
          # working (object construction) degrade to the interpreted path.
          raise SourceEvaluationDisabled.new if fallback.nil?

          cls = decorated_class
          T::Configuration.without_ruby_warnings do
            cls.send(:define_method, name, &fallback)
          end
          cls.send(:private, name)
          return
        end

        generator = lazily_defined_methods[name]
        # A concurrent first call can have already evaluated and removed
        # this entry; the specialized method is installed, so the
        # placeholder's retry dispatch will reach it directly.
        return if generator.nil?

        source = (generator.is_a?(Symbol) ? send(generator) : generator.call).to_s

        cls = decorated_class
        mod = HasLazilySpecializedMethods.compiled_module_for(source)
        companions = lazily_defined_method_companions[name]
        T::Configuration.without_ruby_warnings do
          cls.send(:define_method, name, mod.instance_method(name))
          # Companions are defined by the same source and installed together (see
          # lazily_defined_method_companions). Installing them here -- not via
          # their own placeholder -- means the entry point's first call defines
          # them before it dispatches to them, and a re-eval (after a later prop
          # addition re-enqueues the entry point) refreshes them to the new shape.
          companions&.each { |companion| cls.send(:define_method, companion, mod.instance_method(companion)) }
        end
        cls.send(:private, name)
        companions&.each { |companion| cls.send(:private, companion) }
        # Removing the entry records that no placeholder is installed, so a
        # later prop addition (possible, if unusual: props added after first
        # use) re-enqueues a fresh placeholder instead of being skipped.
        lazily_defined_methods.delete(name)
      end

      sig { params(name: Symbol).void }
      private def eval_lazily_defined_vm_method!(name)
        if !HasLazilySpecializedMethods.lazy_evaluation_enabled?
          raise SourceEvaluationDisabled.new
        end

        generator = lazily_defined_vm_methods[name]
        # See eval_lazily_defined_method!.
        return if generator.nil?

        generator.is_a?(Symbol) ? send(generator) : generator.call

        cls = decorated_class
        cls.send(:private, name)
        lazily_defined_vm_methods.delete(name)
      end

      # checked(:never) - internal definition-time helper; its args (a Symbol
      # name, a fallback proc, and a Symbol naming a zero-arg source-returning
      # generator method) are all in-repo inputs that gain nothing from
      # runtime checking. Adding the `fallback:` kwarg would otherwise route
      # every call through the kwargs-validation wrapper, allocating a kwargs
      # hash + validation objects per prop on every (re)definition -- notably
      # once per inherited prop when subclassing.
      #
      # `generator` is normally a Symbol (not a block) naming a private
      # generator method (e.g. :generate_serialize_source) that's invoked with
      # `send` when the lazy method is finally evaluated. Every internal call
      # site passes the same literal generator name for a given `name`, so this
      # carries the same information as the old per-call block literal with no
      # Proc allocation. For backward compatibility with external
      # DecoratorMethods extensions written against the pre-Symbol calling
      # convention, a trailing block is still accepted and stored in place of
      # the Symbol; see lazily_defined_methods for how each is dispatched.
      #
      # `also_defines` names companion methods that this generator's source also
      # defines and that should be installed alongside `name` from the same
      # compiled module (see lazily_defined_method_companions); pass a frozen
      # constant array so no allocation is added per (re)definition.
      sig { params(name: Symbol, generator: T.nilable(Symbol), fallback: T.untyped, also_defines: T.untyped, blk: T.untyped).void.checked(:never) }
      private def enqueue_lazy_method_definition!(name, generator=nil, fallback: nil, also_defines: nil, &blk)
        generator ||= blk
        methods = lazily_defined_methods
        lazily_defined_method_fallbacks[name] = fallback if fallback
        lazily_defined_method_companions[name] = also_defines if also_defines
        if methods.key?(name)
          # The placeholder installed below is already in place (every prop
          # addition lands here, so this is hit from the second prop of a
          # class onward, and again for every prop re-added to a subclass).
          # It reads the generator from the hash at call time. Every call
          # site names the same generator for a given `name`, so once
          # recorded the entry never actually changes; skip the Hash write
          # (as well as the placeholder re-install) in that -- the common --
          # case.
          return if methods[name] == generator
          methods[name] = generator
          return
        end
        methods[name] = generator

        cls = decorated_class
        if cls.method_defined?(name) || cls.private_method_defined?(name)
          # Ruby does not emit "method redefined" warnings for aliased methods
          # (more robust than undef_method that would create a small window in which the method doesn't exist)
          cls.send(:alias_method, name, name)
        end
        cls.send(:define_method, name) do |*args|
          self.class.decorator.send(:eval_lazily_defined_method!, name)
          send(name, *args)
        end
        if cls.respond_to?(:ruby2_keywords, true)
          cls.send(:ruby2_keywords, name)
        end
        cls.send(:private, name)
      end

      # See enqueue_lazy_method_definition! for the Symbol-or-block convention.
      sig { params(name: Symbol, generator: T.nilable(Symbol), blk: T.untyped).void }
      private def enqueue_lazy_vm_method_definition!(name, generator=nil, &blk)
        generator ||= blk
        methods = lazily_defined_vm_methods
        if methods.key?(name)
          # See enqueue_lazy_method_definition!.
          return if methods[name] == generator
          methods[name] = generator
          return
        end
        methods[name] = generator

        cls = decorated_class
        cls.send(:define_method, name) do |*args|
          self.class.decorator.send(:eval_lazily_defined_vm_method!, name)
          send(name, *args)
        end
        if cls.respond_to?(:ruby2_keywords, true)
          cls.send(:ruby2_keywords, name)
        end
        cls.send(:private, name)
      end

      sig { void }
      def eagerly_define_lazy_methods!
        return if lazily_defined_methods.empty?

        # The frozen_string_literal prefix is applied centrally in
        # compiled_module_for, so both paths flow the same prefixed source.
        source = lazily_defined_methods.values.map { |generator| (generator.is_a?(Symbol) ? send(generator) : generator.call).to_s }.join("\n\n")

        cls = decorated_class
        mod = HasLazilySpecializedMethods.compiled_module_for(source)
        lazily_defined_methods.each_key do |name|
          cls.send(:define_method, name, mod.instance_method(name))
          cls.send(:private, name)
          # Companions are emitted into the same joined source, so they are
          # present in `mod`; install them from it alongside their entry point
          # (see lazily_defined_method_companions).
          companions = lazily_defined_method_companions[name]
          companions&.each do |companion|
            cls.send(:define_method, companion, mod.instance_method(companion))
            cls.send(:private, companion)
          end
        end
        lazily_defined_methods.clear
      end

      sig { void }
      def eagerly_define_lazy_vm_methods!
        return if lazily_defined_vm_methods.empty?

        lazily_defined_vm_methods.values.each { |generator| generator.is_a?(Symbol) ? send(generator) : generator.call }

        cls = decorated_class
        lazily_defined_vm_methods.each_key { |name| cls.send(:private, name) }
        lazily_defined_vm_methods.clear
      end
    end
  end
end
