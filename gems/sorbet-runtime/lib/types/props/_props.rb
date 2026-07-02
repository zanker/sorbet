# frozen_string_literal: true
# typed: true

# A mixin for defining typed properties (attributes).
# To get serialization methods (to/from JSON-style hashes), add T::Props::Serializable.
# To get a constructor based on these properties, inherit from T::Struct.
module T::Props
  extend T::Helpers

  #####
  # CAUTION: This mixin is used in hundreds of classes; we want to keep its surface area as narrow
  # as possible and avoid polluting (and possibly conflicting with) the classes that use it.
  #
  # It currently has *zero* instance methods; let's try to keep it that way.
  # For ClassMethods (below), try to add things to T::Props::Decorator instead unless you are sure
  # it needs to be exposed here.
  #####

  module ClassMethods
    extend T::Sig
    extend T::Helpers

    # The only runtime check the `prop`/`const` sigs perform is `name: Symbol` (`cls`/`rules` are
    # `T.untyped`). Their sigs are `checked(:never)` so the per-definition call does not route through
    # a CallValidation wrapper; the hand-rolled guard in `prop`/`const` reproduces that one check.
    # Hoisted so both the `error_message_for_obj` text and the `type` reported to the handler come
    # from the identical coerced-`Symbol` type object the wrapper used.
    PROP_NAME_TYPE = T::Utils.coerce(Symbol)
    private_constant :PROP_NAME_TYPE

    # Whether the hand-rolled `name: Symbol` guard should fire. The original sigs had no explicit
    # `.checked`, so their `name` enforcement followed `default_checked_level`: with checks off
    # (`:never`, or `:tests` with tests-checking disabled) the sig was left unwrapped and did *no*
    # name check -- `decorator.prop_defined` then coerced a non-Symbol name via `to_sym`. This
    # mirrors `CallValidation.dispatch_wrap`'s wrap decision against that default level so the guard
    # only raises when the old wrapper would have. Evaluation order matters: `check_tests?` must run
    # only for a `:tests` level, since reading it trapdoors `enable_checking_in_tests`. Read lazily
    # (callers gate on a non-Symbol name first) so a plain `require` does not read
    # `default_checked_level` and thereby forbid a later `T::Configuration.default_checked_level=`.
    def self.prop_name_check_active?
      level = T::Private::RuntimeLevels.default_checked_level
      level == :always || (level == :tests && T::Private::RuntimeLevels.check_tests?)
    end

    def props
      decorator.props
    end
    def plugins
      @plugins ||= []
    end

    def decorator_class
      Decorator
    end

    def decorator
      @decorator ||= decorator_class.new(self)
    end
    def reload_decorator!
      @decorator = decorator_class.new(self)
    end

    # Define a new property. See {file:README.md} for some concrete
    #  examples.
    #
    # Defining a property defines a method with the same name as the
    # property, that returns the current value, and a `prop=` method
    # to set its value. Properties will be inherited by subclasses of
    # a document class.
    #
    # @param name [Symbol] The name of this property
    # @param cls [Class,T::Types::Base] The type of this
    #   property. If the type is itself a `Document` subclass, this
    #   property will be recursively serialized/deserialized.
    # @param rules [Hash] Options to control this property's behavior.
    # @option rules [T::Boolean,Symbol] :optional If `true`, this property
    #   is never required to be set before an instance is serialized.
    #   If `:on_load` (default), when this property is missing or nil, a
    #   new model cannot be saved, and an existing model can only be
    #   saved if the property was already missing when it was loaded.
    #   If `false`, when the property is missing/nil after deserialization, it
    #   will be set to the default value (as defined by the `default` or
    #   `factory` option) or will raise if they are not present.
    #   Deprecated: For `Model`s, if `:optional` is set to the special value
    #   `:existing`, the property can be saved as nil even if it was
    #   deserialized with a non-nil value. (Deprecated because there should
    #   never be a need for this behavior; the new behavior of non-optional
    #   properties should be sufficient.)
    # @option rules [Array] :enum An array of legal values; The
    #  property is required to take on one of those values.
    # @option rules [T::Boolean] :dont_store If true, this property will
    #   not be saved on the hash resulting from
    #   {T::Props::Serializable#serialize}
    # @option rules [Object] :ifunset A value to be returned if this
    #   property is requested but has never been set (is set to
    #   `nil`). It is applied at property-access time, and never saved
    #   back onto the object or into the database.
    #
    #   ``:ifunset`` is considered **DEPRECATED** and should not be used
    #    in new code, in favor of just setting a default value.
    # @option rules [Model, Symbol, Proc] :foreign A model class that this
    #  property is a reference to. Passing `:foreign` will define a
    #  `:"#{name}_"` method, that will load and return the
    #  corresponding foreign model.
    #
    #  A symbol can be passed to avoid load-order dependencies; It
    #  will be lazily resolved relative to the enclosing module of the
    #  defining class.
    #
    #  A callable (proc or method) can be passed to dynamically specify the
    #  foreign model. This will be passed the object instance so that other
    #  properties of the object can be used to determine the relevant model
    #  class. It should return a string/symbol class name or the foreign model
    #  class directly.
    #
    # @option rules [Object] :default A default value that will be set
    #   by `#initialize` if none is provided in the initialization
    #   hash. This will not affect objects loaded by {.from_hash}.
    # @option rules [Proc] :factory A `Proc` that will be called to
    #   generate an initial value for this prop on `#initialize`, if
    #   none is provided.
    # @option rules [T::Boolean] :immutable If true, this prop cannot be
    #   modified after an instance is created or loaded from a hash.
    # @option rules [T::Boolean] :override It is an error to redeclare a
    #   `prop` that has already been declared (including on a
    #   superclass), unless `:override` is set to `true`.
    # @option rules [Symbol, Array] :redaction A redaction directive that may
    #   be passed to Chalk::Tools::RedactionUtils.redact_with_directive to
    #   sanitize this parameter for display. Will define a
    #   `:"#{name}_redacted"` method, which will return the value in sanitized
    #   form.
    #
    # @return [void]
    sig { params(name: Symbol, cls: T.untyped, rules: T.untyped).void.checked(:never) }
    def prop(name, cls, **rules)
      # Reproduces the `name: Symbol` check the (now-unchecked) sig used to perform: same message,
      # kind, name, type, value, and `T::Configuration.call_validation_error_handler` routing -- but
      # only when the default check level would have wrapped the sig (see `prop_name_check_active?`).
      # `PROP_SIG` is captured from the known owner so the report is correct even when `self` is a
      # subclass that reached this body via a `super`-forwarding override of `prop`.
      if !name.is_a?(Symbol) && T::Props::ClassMethods.prop_name_check_active?
        T::Private::Methods::CallValidation.report_error(
          PROP_SIG,
          PROP_NAME_TYPE.error_message_for_obj(name),
          'Parameter',
          :name,
          PROP_NAME_TYPE,
          name,
          caller_offset: -1,
        )
      end
      cls = T::Utils.coerce(cls) if !cls.is_a?(Module)
      decorator.prop_defined(name, cls, rules)
      # Match the `.void` wrapper's return sentinel byte-for-byte.
      T::Private::Types::Void::VOID
    end

    # Validates the value of the specified prop. This method allows the caller to
    #  validate a value for a prop without having to set the data on the instance.
    #  Throws if invalid.
    #
    # @param prop [Symbol]
    # @param val [Object]
    # @return [void]
    def validate_prop_value(prop, val)
      decorator.validate_prop_value(prop, val)
    end

    # Needs to be documented
    def plugin(mod)
      decorator.plugin(mod)
    end

    # Shorthand helper to define a `prop` with `immutable => true`
    sig { params(name: Symbol, cls: T.untyped, rules: T.untyped).void.checked(:never) }
    def const(name, cls, **rules)
      # The name check must precede the immutable-argument check: the old sig wrapper raised the name
      # TypeError before `const`'s body ran, so a bad name wins over the `ArgumentError` below. Gated
      # on the default check level (see `prop_name_check_active?`) and reported against `CONST_SIG`
      # from the known owner, for the same reasons as `prop` above.
      if !name.is_a?(Symbol) && T::Props::ClassMethods.prop_name_check_active?
        T::Private::Methods::CallValidation.report_error(
          CONST_SIG,
          PROP_NAME_TYPE.error_message_for_obj(name),
          'Parameter',
          :name,
          PROP_NAME_TYPE,
          name,
          caller_offset: -1,
        )
      end
      if rules.key?(:immutable)
        Kernel.raise ArgumentError.new("Cannot pass 'immutable' argument when using 'const' keyword to define a prop")
      end

      rules[:immutable] = true
      self.prop(name, cls, **rules)
      # Match the `.void` wrapper's return sentinel byte-for-byte.
      T::Private::Types::Void::VOID
    end

    # Run the (unchecked) sig blocks now so `prop`/`const` are installed as their plain bodies rather
    # than the lazy first-call shim. Without this, the very first process-wide call would reach the
    # body through an extra shim frame, shifting the `caller_offset: -1` above by one; unwrapping here
    # keeps the reported Caller location identical on every call, including the first. Capture each
    # resulting Signature from the known owner (`instance_method` on this module) so the guard's
    # `report_error` names `T::Props::ClassMethods#prop`/`#const` regardless of how `self` reached it
    # -- notably a subclass override forwarding via `super`, where a `method(__method__)` lookup on
    # `self` would resolve to the unregistered override and hand `report_error` a `nil` signature.
    PROP_SIG = T::Private::Methods.run_sig_block_for_method(instance_method(:prop))
    CONST_SIG = T::Private::Methods.run_sig_block_for_method(instance_method(:const))
    private_constant :PROP_SIG, :CONST_SIG

    def included(child)
      decorator.model_inherited(child)
      super
    end

    def prepended(child)
      decorator.model_inherited(child)
      super
    end

    def extended(child)
      decorator.model_inherited(child.singleton_class)
      super
    end

    def inherited(child)
      decorator.model_inherited(child)
      super
    end
  end
  mixes_in_class_methods(ClassMethods)
end
