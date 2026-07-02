# frozen_string_literal: true
# typed: strict

module T::Props
  module Private
    module SetterFactory
      extend T::Sig

      SetterProc = T.type_alias { T.proc.params(val: T.untyped).void }
      ValueValidationProc = T.type_alias { T.proc.params(val: T.untyped).void }
      # Same validation/assignment as SetterProc, but takes the instance
      # explicitly so per-prop construction/prop_set paths skip the
      # self-rebinding instance_exec dispatch.
      BoundSetterProc = T.type_alias { T.proc.params(instance: T.untyped, val: T.untyped).void }
      ValidateProc = T.type_alias { T.proc.params(prop: Symbol, value: T.untyped).void }

      sig do
        params(
          klass: T.all(T::Module[T.anything], T::Props::ClassMethods),
          prop: Symbol,
          rules: T::Hash[Symbol, T.untyped]
        )
        .returns([SetterProc, ValueValidationProc, BoundSetterProc])
        .checked(:never)
      end
      def self.build_setter_proc(klass, prop, rules)
        # Our nil check works differently than a simple T.nilable for various
        # reasons (including the `raise_on_nil_write` setting and the existence
        # of defaults & factories), so unwrap any T.nilable and do a check
        # manually.
        non_nil_type = T::Utils::Nilable.get_underlying_type_object(rules.fetch(:type_object))
        accessor_key = rules.fetch(:accessor_key)
        validate = rules[:setter_validate]

        # Use separate methods in order to ensure that we only close over necessary
        # variables
        if nilable_write?(rules)
          if validate.nil? && non_nil_type.is_a?(T::Types::Simple)
            simple_nilable_proc(prop, accessor_key, non_nil_type.raw_type, klass)
          else
            nilable_proc(prop, accessor_key, non_nil_type, klass, validate)
          end
        else
          if validate.nil? && non_nil_type.is_a?(T::Types::Simple)
            simple_non_nil_proc(prop, accessor_key, non_nil_type.raw_type, klass)
          else
            non_nil_proc(prop, accessor_key, non_nil_type, klass, validate)
          end
        end
      end

      # Whether `build_setter_proc` picks the nilable pair
      # (`simple_nilable_proc`/`nilable_proc`, which write `nil` unconditionally
      # without validation) rather than the non-nil pair
      # (`simple_non_nil_proc`/`non_nil_proc`). Exposed so InitializerGenerator
      # can select matching fast-path shapes for the generated initializer
      # without duplicating (and risking drift from) this decision.
      #
      # It seems like a bug that an explicit `default: nil` affects the
      # behavior of setters, but some existing code relies on this behavior.
      sig { params(rules: T::Props::Decorator::Rules).returns(T::Boolean).checked(:never) }
      def self.nilable_write?(rules)
        has_explicit_nil_default = rules.key?(:default) && rules.fetch(:default).nil?
        !T::Props::Utils.need_nil_write_check?(rules) || has_explicit_nil_default
      end

      # The raw type name for `rules` if its setter shape can be replicated by
      # a bare `val.is_a?(::Name)` check -- i.e. the same condition
      # `build_setter_proc` uses to pick `simple_non_nil_proc`/
      # `simple_nilable_proc` over the `non_nil_proc`/`nilable_proc` fallback
      # (no custom `setter_validate`, and a `T::Types::Simple` non-nil type) --
      # and only when the raw type/defining class names round-trip (see
      # `roundtripping_module_name`) so `::Name` is safe to interpolate as an
      # absolute reference. Returns nil otherwise.
      #
      # Any type that a bare `nil` would satisfy is excluded. Callers use a
      # passing `val.is_a?(::Name)` check as a proxy for "the hash held this
      # prop" -- a missing key reads back as `nil`, so a raw type `nil` itself
      # is an instance of (`NilClass` and its ancestors `Object`, `Kernel`,
      # `BasicObject`) would let a missing key match, over-counting `found` and
      # silently swallowing a genuinely unrecognized key. `FalseClass` is
      # excluded too: a missing key reads as `nil` (not `false`) so it would be
      # safe, but excluding it keeps the "no Ruby-falsy raw type is inlined"
      # rule simple and matches the original conservative intent.
      sig { params(rules: T::Props::Decorator::Rules).returns(T.nilable(String)).checked(:never) }
      def self.inline_type_name(rules)
        return nil unless rules[:setter_validate].nil?

        non_nil_type = T::Utils::Nilable.get_underlying_type_object(rules.fetch(:type_object))
        return nil unless non_nil_type.is_a?(T::Types::Simple)

        raw_type = non_nil_type.raw_type
        return nil if nil.is_a?(raw_type) || raw_type == FalseClass

        roundtripping_module_name(raw_type)
      end

      # The unwrapped non-nil type object for `rules` when its setter is the
      # plain `non_nil_proc` whose validate-free happy path is exactly
      # `non_nil_type.recursively_valid?(val)` followed by an unconditional ivar
      # write -- i.e. the same conditions `build_setter_proc` uses to pick
      # `non_nil_proc` over `simple_non_nil_proc`/the nilable pair, restricted to
      # the case with no custom `setter_validate`. Returns nil otherwise.
      #
      # Requires a non-`Simple` non-nil type (Simple shapes take the cheaper
      # bare `is_a?` path via `inline_type_name`) and a non-nilable write shape
      # (so `non_nil_proc`, not `nilable_proc`, is the setter -- meaning the
      # happy path has no separate nil arm). InitializerGenerator stores the
      # returned object in its per-class data array and inlines
      # `recursively_valid?` against it, falling through to the untouched setter
      # proc on the invalid arm, so error class/message, the
      # `raise_pretty_error` path, and the set-after-soft-error behavior are
      # unchanged.
      sig { params(rules: T::Props::Decorator::Rules).returns(T.nilable(T::Types::Base)).checked(:never) }
      def self.inline_recursively_valid_type(rules)
        return nil unless rules[:setter_validate].nil?
        return nil if nilable_write?(rules)

        non_nil_type = T::Utils::Nilable.get_underlying_type_object(rules.fetch(:type_object))
        return nil if non_nil_type.is_a?(T::Types::Simple)

        non_nil_type
      end

      # For the two Simple-type shapes that `build_setter_proc` would otherwise
      # handle with `simple_non_nil_proc`/`simple_nilable_proc`, install a
      # specialized `name=` method compiled from source (an ISEQ with an
      # inline-cached `@ivar=` and `is_a?`) instead of `define_method(&proc)`'s
      # closure-based bmethod. Returns true iff it defined such a method; the
      # caller falls back to `define_method(&rules[:setter_proc])` otherwise.
      #
      # Eligible only when the type validation and assignment are byte-identical
      # to the two simple procs: `setter_validate` is nil, the non-nil type is a
      # `T::Types::Simple`, the prop name is a plain identifier, and both the raw
      # type and defining class have names that round-trip back to the exact same
      # module (so `::Name` in the source binds to the captured module, matching
      # the closure). Everything else keeps the proc.
      #
      # The source is eval'd with this file's `__FILE__`, mirroring the closures'
      # `source_location` so `model_inherited`'s setter-clobber check (which
      # compares against decorator.rb) stays false for these fast setters.
      sig do
        params(
          klass: T.all(T::Module[T.anything], T::Props::ClassMethods),
          prop: Symbol,
          rules: T::Hash[Symbol, T.untyped],
        )
        .returns(T::Boolean)
        .checked(:never)
      end
      def self.try_define_setter_method(klass, prop, rules)
        return false unless rules[:setter_validate].nil?

        non_nil_type = T::Utils::Nilable.get_underlying_type_object(rules.fetch(:type_object))
        return false unless non_nil_type.is_a?(T::Types::Simple)

        # The defining class's name is identical for every prop on the class and
        # is nil for anonymous classes, so bail on it before the `prop.to_s`
        # allocation and raw-type round-trip below: an anonymous class can never
        # host a `::Name`-referencing ISEQ setter regardless of the prop.
        klass_name = roundtripping_module_name(klass)
        return false if klass_name.nil?

        prop_s = prop.to_s
        return false unless prop_s.match?(T::Props::Decorator::SAFE_LITERAL_DEF_NAME)

        type_name = roundtripping_module_name(non_nil_type.raw_type)
        return false if type_name.nil?

        # Matches build_setter_proc's branch: an explicit nil default or a prop
        # that needs no nil-write check assigns unconditionally (nilable shape).
        nil_check = nilable_write?(rules) ? "val.nil? || " : ""

        klass.class_eval(<<~RUBY, __FILE__, __LINE__ + 1)
          def #{prop_s}=(val)
            unless #{nil_check}val.is_a?(::#{type_name})
              ::T::Props::Private::SetterFactory.raise_pretty_error(::#{klass_name}, :#{prop_s}, ::T::Utils.coerce(::#{type_name}), val)
            end
            @#{prop_s} = val
          end
        RUBY
        true
      end

      # Returns the module's canonical name only if it resolves back to the exact
      # same module from the top level (guarding against anonymous classes,
      # mangled/shadowed names, and `name`/`to_s` overrides), so it is safe to
      # interpolate as an absolute `::Name` reference. Uses the same mangler as
      # SerdeTransform for parity with `--sorbet-packages` mode.
      #
      # Not `private_class_method`: also used by InitializerGenerator to
      # validate `::Name` references for its inlined `is_a?` checks.
      sig { params(mod: T::Module[T.anything]).returns(T.nilable(String)).checked(:never) }
      def self.roundtripping_module_name(mod)
        name = T::Configuration.module_name_mangler.call(mod)
        return nil if name.nil?
        begin
          Object.const_get(name).equal?(mod) ? name : nil
        rescue NameError
          nil
        end
      end

      sig do
        params(
          prop: Symbol,
          accessor_key: Symbol,
          non_nil_type: T::Module[T.anything],
          klass: T.all(T::Module[T.anything], T::Props::ClassMethods),
        )
        .returns([SetterProc, ValueValidationProc, BoundSetterProc])
      end
      private_class_method def self.simple_non_nil_proc(prop, accessor_key, non_nil_type, klass)
        [
          proc do |val|
            unless val.is_a?(non_nil_type)
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                T::Utils.coerce(non_nil_type),
                val,
              )
            end
            instance_variable_set(accessor_key, val)
          end,
          proc do |val|
            unless val.is_a?(non_nil_type)
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                T::Utils.coerce(non_nil_type),
                val,
              )
            end
          end,
          # The ivar set is unconditional, exactly as above: the value must
          # still be set when call_validation_error_handler does not raise.
          proc do |instance, val|
            unless val.is_a?(non_nil_type)
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                T::Utils.coerce(non_nil_type),
                val,
              )
            end
            instance.instance_variable_set(accessor_key, val)
          end,
        ]
      end

      sig do
        params(
          prop: Symbol,
          accessor_key: Symbol,
          non_nil_type: T::Types::Base,
          klass: T.all(T::Module[T.anything], T::Props::ClassMethods),
          validate: T.nilable(ValidateProc)
        )
        .returns([SetterProc, ValueValidationProc, BoundSetterProc])
      end
      private_class_method def self.non_nil_proc(prop, accessor_key, non_nil_type, klass, validate)
        [
          proc do |val|
            # this use of recursively_valid? is intentional: unlike for
            # methods, we want to make sure data at the 'edge'
            # (e.g. models that go into databases or structs serialized
            # from disk) are correct, so we use more thorough runtime
            # checks there
            if non_nil_type.recursively_valid?(val)
              validate&.call(prop, val)
            else
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                non_nil_type,
                val,
              )
            end
            instance_variable_set(accessor_key, val)
          end,
          proc do |val|
            # this use of recursively_valid? is intentional: unlike for
            # methods, we want to make sure data at the 'edge'
            # (e.g. models that go into databases or structs serialized
            # from disk) are correct, so we use more thorough runtime
            # checks there
            if non_nil_type.recursively_valid?(val)
              validate&.call(prop, val)
            else
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                non_nil_type,
                val,
              )
            end
          end,
          # The ivar set is unconditional, exactly as above: the value must
          # still be set when call_validation_error_handler does not raise.
          proc do |instance, val|
            if non_nil_type.recursively_valid?(val)
              validate&.call(prop, val)
            else
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                non_nil_type,
                val,
              )
            end
            instance.instance_variable_set(accessor_key, val)
          end,
        ]
      end

      sig do
        params(
          prop: Symbol,
          accessor_key: Symbol,
          non_nil_type: T::Module[T.anything],
          klass: T.all(T::Module[T.anything], T::Props::ClassMethods),
        )
        .returns([SetterProc, ValueValidationProc, BoundSetterProc])
      end
      private_class_method def self.simple_nilable_proc(prop, accessor_key, non_nil_type, klass)
        [
          proc do |val|
            unless val.nil? || val.is_a?(non_nil_type)
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                T::Utils.coerce(non_nil_type),
                val,
              )
            end
            instance_variable_set(accessor_key, val)
          end,
          proc do |val|
            unless val.nil? || val.is_a?(non_nil_type)
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                T::Utils.coerce(non_nil_type),
                val,
              )
            end
          end,
          # The ivar set is unconditional, exactly as above: the value must
          # still be set when call_validation_error_handler does not raise.
          proc do |instance, val|
            unless val.nil? || val.is_a?(non_nil_type)
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                T::Utils.coerce(non_nil_type),
                val,
              )
            end
            instance.instance_variable_set(accessor_key, val)
          end,
        ]
      end

      sig do
        params(
          prop: Symbol,
          accessor_key: Symbol,
          non_nil_type: T::Types::Base,
          klass: T.all(T::Module[T.anything], T::Props::ClassMethods),
          validate: T.nilable(ValidateProc),
        )
        .returns([SetterProc, ValueValidationProc, BoundSetterProc])
      end
      private_class_method def self.nilable_proc(prop, accessor_key, non_nil_type, klass, validate)
        [
          proc do |val|
            if val.nil?
              instance_variable_set(accessor_key, nil)
            # this use of recursively_valid? is intentional: unlike for
            # methods, we want to make sure data at the 'edge'
            # (e.g. models that go into databases or structs serialized
            # from disk) are correct, so we use more thorough runtime
            # checks there
            elsif non_nil_type.recursively_valid?(val)
              validate&.call(prop, val)
              instance_variable_set(accessor_key, val)
            else
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                non_nil_type,
                val,
              )
              instance_variable_set(accessor_key, val)
            end
          end,
          proc do |val|
            if val.nil?
            # this use of recursively_valid? is intentional: unlike for
            # methods, we want to make sure data at the 'edge'
            # (e.g. models that go into databases or structs serialized
            # from disk) are correct, so we use more thorough runtime
            # checks there
            elsif non_nil_type.recursively_valid?(val)
              validate&.call(prop, val)
            else
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                non_nil_type,
                val,
              )
            end
          end,
          # Branch structure (including the set-after-soft-error in the
          # invalid arm) replicated exactly from the first proc above.
          proc do |instance, val|
            if val.nil?
              instance.instance_variable_set(accessor_key, nil)
            elsif non_nil_type.recursively_valid?(val)
              validate&.call(prop, val)
              instance.instance_variable_set(accessor_key, val)
            else
              T::Props::Private::SetterFactory.raise_pretty_error(
                klass,
                prop,
                non_nil_type,
                val,
              )
              instance.instance_variable_set(accessor_key, val)
            end
          end,
        ]
      end

      sig do
        params(
          klass: T.all(T::Module[T.anything], T::Props::ClassMethods),
          prop: Symbol,
          type: T.any(T::Types::Base, T::Module[T.anything]),
          val: T.untyped,
        )
        .void
      end
      def self.raise_pretty_error(klass, prop, type, val)
        base_message = "Can't set #{klass.name}.#{prop} to #{val.inspect} (instance of #{val.class}) - need a #{type}"

        pretty_message = "Parameter '#{prop}': #{base_message}\n"
        caller_loc = caller_locations.find { |l| !l.to_s.include?('sorbet-runtime/lib/types/props') }
        if caller_loc
          pretty_message += "Caller: #{caller_loc.path}:#{caller_loc.lineno}\n"
        end

        T::Configuration.call_validation_error_handler(
          nil,
          message: base_message,
          pretty_message: pretty_message,
          kind: 'Parameter',
          name: prop,
          type: type,
          value: val,
          location: caller_loc,
        )
      end
    end
  end
end
