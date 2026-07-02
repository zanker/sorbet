# frozen_string_literal: true
# typed: false

module T::Props::WeakConstructor
  include T::Props::Optional
  extend T::Sig

  # Shared default so zero-arg construction doesn't allocate a fresh Hash;
  # the construct_props_* methods only ever read from `hash`.
  EMPTY_HASH = T.let({}.freeze, T::Hash[Symbol, T.untyped])
  private_constant :EMPTY_HASH

  # checked(:never) - O(runtime object construction)
  sig { params(hash: T::Hash[Symbol, T.untyped]).void.checked(:never) }
  def initialize(hash=EMPTY_HASH)
    hash_keys_matching_props = __t_props_generated_initialize(hash)

    if hash_keys_matching_props < hash.size
      decorator = self.class.decorator
      raise ArgumentError.new("#{self.class}: Unrecognized properties: #{(hash.keys - decorator.props.keys).join(', ')}")
    end
  end

  private def __t_props_generated_initialize(hash)
    # No-op; will be overridden if there are any props.
    #
    # To see the definition for class `Foo`, run `Foo.decorator.send(:generate_initialize_source)`
    0
  end
end

module T::Props::WeakConstructor::DecoratorMethods
  include T::Props::HasLazilySpecializedMethods::DecoratorMethods
  extend T::Sig

  # Hand-written (non-generated) equivalent of the generated initializer's
  # delegating body. Installed as the fallback when lazy evaluation has been
  # disabled before this class's initializer was specialized, so construction
  # never depends on class_eval being available. Reads the props at call time,
  # so it stays correct as props are added.
  INTERPRETED_INITIALIZE_FALLBACK = lambda do |hash|
    decorator = self.class.decorator
    decorator.construct_props_with_defaults(self, hash) +
      decorator.construct_props_without_defaults(self, hash)
  end
  private_constant :INTERPRETED_INITIALIZE_FALLBACK

  def add_prop_definition(prop, rules)
    res = super
    enqueue_lazy_method_definition!(:__t_props_generated_initialize, :generate_initialize_source, fallback: INTERPRETED_INITIALIZE_FALLBACK)
    res
  end

  # Bulk-import counterpart of #add_prop_definition (see
  # T::Props::Decorator#import_inherited_props). The generated initializer is a
  # pure function of the (now-imported) prop shape, so enqueuing the placeholder
  # once reproduces exactly what the per-prop path leaves behind.
  def import_inherited_props(parent_props, parent_decorator)
    super
    enqueue_lazy_method_definition!(:__t_props_generated_initialize, :generate_initialize_source, fallback: INTERPRETED_INITIALIZE_FALLBACK)
  end

  private def generate_initialize_source
    with_owner = method(:construct_props_with_defaults).owner
    without_owner = method(:construct_props_without_defaults).owner

    # Only the two stock DecoratorMethods modules have source we can replicate;
    # anything else (a plugin override of either method) forces a delegating
    # body that dispatches through the overridden methods exactly as before.
    stock = with_owner == T::Props::WeakConstructor::DecoratorMethods
    semantics =
      if without_owner == T::Props::Constructor::DecoratorMethods
        T::Props::Private::InitializerGenerator::CONSTRUCTOR
      elsif without_owner == T::Props::WeakConstructor::DecoratorMethods
        T::Props::Private::InitializerGenerator::WEAK_CONSTRUCTOR
      else
        stock = false
        T::Props::Private::InitializerGenerator::WEAK_CONSTRUCTOR
      end

    T::Props::Private::InitializerGenerator.generate(
      decorated_class,
      props_with_defaults || {},
      props_without_defaults || {},
      semantics,
      stock,
      props,
    )
  end

  # Set values for all props that have no defaults. Ignore any not present.
  #
  # @return [Integer] A count of props that we successfully initialized (which
  # we'll use to check for any unrecognized input.)
  #
  # checked(:never) - O(runtime object construction)
  sig { params(instance: T::Props::WeakConstructor, hash: T::Hash[Symbol, T.untyped]).returns(Integer).checked(:never) }
  def construct_props_without_defaults(instance, hash)
    # Use `each_pair` rather than `count` because, as of Ruby 2.6, the latter delegates to Enumerator
    # and therefore allocates for each entry.
    result = 0
    props_without_defaults&.each_pair do |p, bound_setter|
      if hash.key?(p)
        bound_setter.call(instance, hash[p])
        result += 1
      end
    end
    result
  end

  # Set values for all props that have defaults. Use the default if and only if
  # the prop key isn't in the input.
  #
  # @return [Integer] A count of props that we successfully initialized (which
  # we'll use to check for any unrecognized input.)
  #
  # checked(:never) - O(runtime object construction)
  sig { params(instance: T::Props::WeakConstructor, hash: T::Hash[Symbol, T.untyped]).returns(Integer).checked(:never) }
  def construct_props_with_defaults(instance, hash)
    # Use `each_pair` rather than `count` because, as of Ruby 2.6, the latter delegates to Enumerator
    # and therefore allocates for each entry.
    result = 0
    props_with_defaults&.each_pair do |p, default_struct|
      if hash.key?(p)
        default_struct.bound_setter_proc.call(instance, hash[p])
        result += 1
      else
        default_struct.set_default(instance)
      end
    end
    result
  end
end
