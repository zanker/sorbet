# frozen_string_literal: true
# typed: strict

module T::Props
  module Private
    # Generates a specialized `__t_props_generated_initialize` implementation for
    # a subclass of T::Props::WeakConstructor (and, via the `constructor`
    # semantics, T::Props::Constructor).
    #
    # This replaces the generic per-instance dispatch through
    # `construct_props_with_defaults` / `construct_props_without_defaults` (each
    # of which iterates a Hash and calls a bound setter proc per prop) with a
    # single straight-line method compiled once per class. Setter validation and
    # error reporting still go through the exact same bound setter procs (looked
    # up from a frozen per-class data array), so semantics -- including error
    # classes, messages, the set-even-when-the-handler-does-not-raise behavior,
    # and the `val || hash.key?` count -- are byte-identical to the interpreted
    # path. The wins come from removing the two decorator dispatches, the two
    # `Hash#each_pair` loops, and (for the common default shapes) the
    # `ApplyDefault` virtual dispatch.
    module InitializerGenerator
      extend T::Sig

      # Semantics for props without defaults: Constructor raises on a missing
      # required prop, WeakConstructor silently ignores absent props.
      CONSTRUCTOR = :constructor
      WEAK_CONSTRUCTOR = :weak_constructor

      # Builds the source for `__t_props_generated_initialize(hash)` and, as a
      # side effect, installs the frozen runtime-object array the source reads
      # from via a `__t_props_init_data` singleton method on `cls`.
      #
      # Returns a delegating body (calling the two decorator methods exactly as
      # the interpreted path does) when the decorator methods have been
      # overridden away from the stock modules, or when any prop name is not a
      # plain identifier (hyphens are valid in prop names but not in ivar/def
      # syntax).
      T::Sig::WithoutRuntime.sig do
        params(
          cls: T::Module[T.anything],
          props_with_defaults: T::Hash[Symbol, T::Props::Private::ApplyDefault],
          props_without_defaults: T::Hash[Symbol, T::Props::Private::SetterFactory::BoundSetterProc],
          without_defaults_semantics: Symbol,
          stock_decorator_methods: T::Boolean,
          all_props: T::Hash[Symbol, T::Props::Decorator::Rules],
        )
          .returns(String)
          .checked(:never)
      end
      def self.generate(cls, props_with_defaults, props_without_defaults, without_defaults_semantics, stock_decorator_methods, all_props)
        safe_names = props_with_defaults.each_key.all? { |p| safe_name?(p) } &&
                     props_without_defaults.each_key.all? { |p| safe_name?(p) }

        if !stock_decorator_methods || !safe_names
          return delegating_source
        end

        data = []
        parts = []

        # `all_props` (a frozen `@props` snapshot) is read at a different instant
        # than the live `props_with_defaults`/`props_without_defaults` hashes we
        # iterate here: `Optional::DecoratorMethods#add_prop_definition` mutates
        # those live hashes in place *before* `super` republishes `@props`, so a
        # concurrent prop addition can make a key visible in the live hash before
        # it lands in this snapshot. We therefore look it up with `[]` (not
        # `fetch`) and treat a missing entry as "no inline fast path" -- the
        # non-inlined branch is always correct, so a racy generation just loses
        # one prop's optimization instead of raising `KeyError`.
        props_with_defaults.each_pair do |prop, apply_default|
          idx = data.size
          data << apply_default
          rules = all_props[prop]
          type_idx = maybe_store_recursively_valid_type(data, rules)
          parts << with_default_part(prop, apply_default, idx, rules, type_idx)
        end

        props_without_defaults.each_pair do |prop, bound_setter|
          idx = data.size
          data << bound_setter
          rules = all_props[prop]
          parts << if without_defaults_semantics == CONSTRUCTOR
            type_idx = maybe_store_recursively_valid_type(data, rules)
            constructor_without_default_part(prop, idx, rules, type_idx)
          else
            weak_without_default_part(prop, idx)
          end
        end

        frozen_data = data.freeze
        T::Configuration.without_ruby_warnings do
          cls.define_singleton_method(:__t_props_init_data) { frozen_data }
        end

        <<~RUBY
          def __t_props_generated_initialize(hash)
            found = 0
            data = self.class.__t_props_init_data
            #{parts.join("\n\n")}
            found
          end
        RUBY
      end

      T::Sig::WithoutRuntime.sig { params(prop: Symbol).returns(T::Boolean).checked(:never) }
      private_class_method def self.safe_name?(prop)
        !!T::Props::Decorator::SAFE_LITERAL_DEF_NAME.match?(prop.to_s)
      end

      # If `rules` names a complex (non-Simple) prop whose setter is the plain
      # validate-free `non_nil_proc`, append its non-nil type object to `data`
      # and return the index the generated source can read it back from (for an
      # inlined `recursively_valid?` check). Returns nil -- and stores nothing --
      # otherwise, leaving the prop on its existing bound-proc path.
      T::Sig::WithoutRuntime.sig do
        params(data: T::Array[T.anything], rules: T.nilable(T::Props::Decorator::Rules))
          .returns(T.nilable(Integer))
          .checked(:never)
      end
      private_class_method def self.maybe_store_recursively_valid_type(data, rules)
        return nil if rules.nil?

        type = T::Props::Private::SetterFactory.inline_recursively_valid_type(rules)
        return nil if type.nil?

        idx = data.size
        data << type
        idx
      end

      T::Sig::WithoutRuntime.sig { returns(String).checked(:never) }
      private_class_method def self.delegating_source
        <<~RUBY
          def __t_props_generated_initialize(hash)
            decorator = self.class.decorator
            decorator.construct_props_with_defaults(self, hash) +
              decorator.construct_props_without_defaults(self, hash)
          end
        RUBY
      end

      T::Sig::WithoutRuntime.sig do
        params(prop: Symbol, apply_default: T::Props::Private::ApplyDefault, idx: Integer, rules: T.nilable(T::Props::Decorator::Rules), type_idx: T.nilable(Integer))
          .returns(String)
          .checked(:never)
      end
      private_class_method def self.with_default_part(prop, apply_default, idx, rules, type_idx)
        # A passing type check lets us skip straight to the ivar write; the
        # failure arm re-runs the exact bound_setter_proc call the non-inlined
        # branch below always makes (covering nil/invalid values), so error
        # class/message and the "still set the ivar even when the handler
        # doesn't raise" behavior are unchanged. Simple types check with a bare
        # `is_a?`; complex (non-Simple) types with the same
        # `recursively_valid?` the setter's happy path runs, read off the frozen
        # data array. A present key always counts toward `found` (both arms), so
        # the increment is hoisted, matching the non-inlined branch.
        inline_check =
          if rules && (type_name = T::Props::Private::SetterFactory.inline_type_name(rules))
            "val.is_a?(::#{type_name})"
          elsif type_idx
            "data[#{type_idx}].recursively_valid?(val)"
          end

        present_branch = if inline_check
          <<~RUBY
            val = hash[:#{prop}]
            if #{inline_check}
              @#{prop} = val
            else
              data[#{idx}].bound_setter_proc.call(self, val)
            end
            found += 1
          RUBY
        else
          <<~RUBY
            data[#{idx}].bound_setter_proc.call(self, hash[:#{prop}])
            found += 1
          RUBY
        end

        <<~RUBY
          if hash.key?(:#{prop})
            #{present_branch}
          else
            #{default_assignment(prop, apply_default, idx)}
          end
        RUBY
      end

      T::Sig::WithoutRuntime.sig do
        params(prop: Symbol, apply_default: T::Props::Private::ApplyDefault, idx: Integer)
          .returns(String)
          .checked(:never)
      end
      private_class_method def self.default_assignment(prop, apply_default, idx)
        case apply_default
        when T::Props::Private::ApplyPrimitiveDefault
          literal = apply_default.default
          case literal
          # Only immutable, interned values are inlined as literals so that the
          # assigned object is identical to what `set_default` would store. In
          # particular String is intentionally excluded: an `ApplyPrimitiveDefault`
          # String default is a shared frozen instance, but a source literal would
          # allocate a fresh (unfrozen) String on every construction.
          when Integer, Symbol, TrueClass, FalseClass, NilClass
            "@#{prop} = #{literal.inspect}"
          else
            "data[#{idx}].set_default(self)"
          end
        when T::Props::Private::ApplyEmptyArrayDefault
          "@#{prop} = []"
        when T::Props::Private::ApplyEmptyHashDefault
          "@#{prop} = {}"
        else
          "data[#{idx}].set_default(self)"
        end
      end

      T::Sig::WithoutRuntime.sig { params(prop: Symbol, idx: Integer).returns(String).checked(:never) }
      private_class_method def self.weak_without_default_part(prop, idx)
        <<~RUBY
          if hash.key?(:#{prop})
            data[#{idx}].call(self, hash[:#{prop}])
            found += 1
          end
        RUBY
      end

      # The interpreted-parity setter-call-and-error-handling body, verbatim
      # regardless of which wrapper (if any) below embeds it: the `rescue`
      # branch's `hash.key?` re-check is only ever live when this is reached
      # from a context that hasn't already ruled the key present, so nesting
      # it inside such a context (see `constructor_without_default_part`)
      # just makes that check statically-false dead code, not wrong code.
      T::Sig::WithoutRuntime.sig { params(prop: Symbol, idx: Integer).returns(String).checked(:never) }
      private_class_method def self.constructor_setter_call(prop, idx)
        <<~RUBY
          begin
            val = hash[:#{prop}]
            data[#{idx}].call(self, val)
            if val || hash.key?(:#{prop})
              found += 1
            end
          rescue ::TypeError, ::T::Props::InvalidValueError
            if !hash.key?(:#{prop})
              raise ::ArgumentError.new("Missing required prop `#{prop}` for class `\#{self.class.name}`")
            else
              raise
            end
          end
        RUBY
      end

      T::Sig::WithoutRuntime.sig { params(prop: Symbol, idx: Integer, rules: T.nilable(T::Props::Decorator::Rules), type_idx: T.nilable(Integer)).returns(String).checked(:never) }
      private_class_method def self.constructor_without_default_part(prop, idx, rules, type_idx)
        if rules.nil?
          constructor_setter_call(prop, idx)
        elsif T::Props::Private::SetterFactory.nilable_write?(rules)
          # The bound setter's nil arm (`val.nil?`) is exactly
          # `instance_variable_set(accessor_key, nil)` with no validation and
          # no chance to raise, so an absent key (`hash[prop]` reads as nil)
          # can skip the call entirely. A present key -- even an explicitly
          # nil value -- still goes through the genuine call below, since a
          # present non-nil value must still be validated.
          <<~RUBY
            if hash.key?(:#{prop})
              #{constructor_setter_call(prop, idx)}
            else
              @#{prop} = nil
            end
          RUBY
        elsif (type_name = T::Props::Private::SetterFactory.inline_type_name(rules))
          # A passing `is_a?` implies `val` came from the hash: `inline_type_name`
          # only returns a name for a Simple, non-nil-write-checked type that no
          # bare `nil` satisfies (it excludes NilClass and its ancestors, plus
          # FalseClass), so a missing key's implicit `nil` can never match. Thus
          # `found` can be incremented unconditionally, matching
          # the `val || hash.key?(prop)` bookkeeping below when the call
          # would have succeeded. The failure arm re-runs the exact call
          # (covering both an invalid present value and a genuinely missing
          # required prop) so error class/message and the
          # `ArgumentError`-on-missing behavior are unchanged.
          <<~RUBY
            val = hash[:#{prop}]
            if val.is_a?(::#{type_name})
              @#{prop} = val
              found += 1
            else
              #{constructor_setter_call(prop, idx)}
            end
          RUBY
        elsif type_idx
          # Complex (non-Simple) counterpart of the `is_a?` inline above:
          # `recursively_valid?` is the same predicate the plain `non_nil_proc`
          # setter runs on its happy path, read off the frozen data array. Unlike
          # `is_a?` (which no missing-key nil satisfies, so `found` bumps
          # unconditionally there), `recursively_valid?` can pass for a
          # Ruby-falsy value (e.g. `false` for `T::Boolean`), so `found` uses the
          # exact `val || hash.key?` expression `constructor_setter_call` would.
          # The invalid arm re-runs that untouched call, so a genuinely missing
          # required prop still raises the same `ArgumentError` and an invalid
          # present value the same `TypeError`/`InvalidValueError`.
          <<~RUBY
            val = hash[:#{prop}]
            if data[#{type_idx}].recursively_valid?(val)
              @#{prop} = val
              found += 1 if val || hash.key?(:#{prop})
            else
              #{constructor_setter_call(prop, idx)}
            end
          RUBY
        else
          constructor_setter_call(prop, idx)
        end
      end
    end
  end
end
